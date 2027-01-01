// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>

#include "config.hpp"
#include "fabric_apply.hpp"
#include "object_class.hpp"
#include "native_module.hpp"
#include "object_state.hpp"
#include "vm_exception.hpp"
#include "vm_executor.hpp"
#include "vm_opcodes.hpp"
#include <set>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

/// @brief The common type of two arithmetic operands (usual arithmetic conversions).
/// Floating point wins; mixed-sign integers promote to a signed type that can hold both
/// (int64 for 32-bit unsigned), except 64-bit unsigned which stays unsigned (like C).
template <typename L, typename R>
struct PromotedType {
    static auto select() {
        if constexpr (std::is_same_v<L, double> || std::is_same_v<R, double>)
            return double{};
        else if constexpr (std::is_same_v<L, float> || std::is_same_v<R, float>)
            return float{};
        else if constexpr (std::is_same_v<L, R>)
            return L{};
        else if constexpr (std::is_signed_v<L> == std::is_signed_v<R>)
            return std::conditional_t<(sizeof(L) >= sizeof(R)), L, R>{};
        else if constexpr (std::is_unsigned_v<L> ? sizeof(L) == 8 : sizeof(R) == 8)
            return uint64_t{};
        else
            return int64_t{};
    }
    using type = decltype(select());
};

template<typename L, typename R>
static bool match_numeric_values(L lhs, R rhs) {
    if (lhs == 0 && rhs == 0)
        return true;
    if constexpr (std::is_integral_v<L> && std::is_integral_v<R>)
        return std::cmp_equal(lhs, rhs);
    else if constexpr (std::is_same_v<L, R>)
        return lhs == rhs;
    else
        return false;
}

/// @brief LPC truthiness: object handles are true only while their object is alive.
/// Non-zero numbers and other non-void values are true.
static bool is_truthy(const SValue& value) {
    return std::visit([](const auto& v) -> bool {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_arithmetic_v<T>)
            return v != 0;
        else if constexpr (std::is_same_v<T, std::monostate>)
            return false;
        else if constexpr (std::is_same_v<T, LpcObject::HandleType>)
            return !v.expired();
        else
            return true;
    }, value);
}

static bool is_string(const SValue& value) {
    return std::holds_alternative<TemporaryString>(value) || std::holds_alternative<LpcStringRef>(value) ||
        std::holds_alternative<LpcBufferRef>(value);
}

static std::size_t array_index(const SValue& value, std::size_t size) {
    return std::visit([size](const auto& index) -> std::size_t {
        using T = std::decay_t<decltype(index)>;
        if constexpr (std::is_integral_v<T>) {
            if constexpr (std::is_signed_v<T>) {
                if (index < 0)
                    throw std::out_of_range("Array index out of range");
            }
            if (static_cast<uint64_t>(index) >= size)
                throw std::out_of_range("Array index out of range");
            return static_cast<std::size_t>(index);
        } else {
            throw std::runtime_error("Array index must be an integer");
        }
    }, value);
}

static SValue container_value(const lpcvm::DataStack& stack, std::size_t slot,
                             const std::shared_ptr<ManagedRuntime>& fabric) {
    const auto& value = stack[slot];
    if (std::holds_alternative<TemporaryString>(value) || std::holds_alternative<LpcBufferRef>(value)) {
        if (!fabric)
            throw std::runtime_error("Unable to store a string without a fabric");
        return fabric->make_shared_string(stack.string_at(slot));
    }
    return value;
}

static bool next_inventory_iteration(lpcvm::DataStack& stack, std::size_t base,
                                     const lpcvm::ObjectHandle& source, SValue& value) {
    const auto* cursor = std::get_if<lpcvm::ObjectHandle>(&stack[base + 2]);
    const auto* generation = std::get_if<uint64_t>(&stack[base + 3]);
    if (!cursor || !generation)
        throw std::runtime_error("Invalid object iteration state");
    const auto environment = source.lock();
    if (!environment)
        return false;
    const auto* visited = std::get_if<LpcMappingRef>(&stack[base + 1]);
    if (!visited || !*visited)
        throw std::runtime_error("Invalid object iteration state");
    const auto current_generation = (*environment)->inventory_generation();
    auto next = *generation == current_generation
        ? *cursor : (*environment)->get_first_inventory();
    bool found = false;
    while (const auto object = next.lock()) {
        auto current = next;
        next = (*object)->get_next_inventory();
        if (!(*visited)->find({current})) {
            (*visited)->find_or_insert({current});
            value = std::move(current);
            found = true;
            break;
        }
    }
    stack.assign(base + 2, next);
    stack.assign(base + 3, current_generation);
    return found;
}

static void read_environment(lpcvm::DataStack& stack) {
    const auto* handle = std::get_if<lpcvm::ObjectHandle>(&stack.top());
    if (!handle)
        throw std::runtime_error("Environment requires an object handle");
    const auto object = handle->lock();
    const auto environment = object ? (*object)->get_environment() : lpcvm::ObjectHandle{};
    stack.assign(stack.size() - 1, environment);
}

static void execute_containment(lpcvm::DataStack& stack, bool move) {
    const auto base = stack.size() - 2;
    const auto* object = std::get_if<lpcvm::ObjectHandle>(&stack[base + (move ? 1 : 0)]);
    const auto* environment = std::get_if<lpcvm::ObjectHandle>(&stack[base + (move ? 0 : 1)]);
    if (!object || !environment)
        throw std::runtime_error("Containment requires object handles");
    if (move) {
        if (!move_object(*object, *environment))
            throw std::runtime_error("Object move rejected");
        stack.pop();
    } else {
        const auto object_ref = object->lock();
        const auto environment_ref = environment->lock();
        const int32_t contained = object_ref && environment_ref &&
            (*object_ref)->get_environment() == *environment;
        stack.pop_n(2);
        stack.push(contained);
    }
}

// Both LPC catch and the master receive diagnostics from the failing instruction.
static LpcMappingRef exception_mapping(ManagedRuntime& fabric, const ObjectClass* prog,
        const uint8_t* instruction_pc, lpcvm::ObjectRef* party = nullptr) {
    std::string message;
    std::optional<ObjectClass::SourceLocation> location;
    try {
        throw;
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& error) {
        message = error.what();
        // A nested execution (e.g. a master hook) already identified the failing instruction.
        if (const auto* context = dynamic_cast<const lpcvm::ExceptionContext*>(&error)) {
            location = context->source_location();
            if (party) *party = context->party();
        }
    } catch (...) {
        message = "Unknown exception";
    }
    // Capture diagnostics at the failing instruction, before restoring the caller.
    if (!location && prog)
        location = prog->lookup_source_location(instruction_pc);
    auto mapping = fabric.make_container<LpcMappingRef>(5);
    const auto put_string = [&](std::string_view key, std::string_view value) {
        mapping->find_or_insert({fabric.make_shared_string(key)}).value =
            fabric.make_shared_string(value);
    };
    const auto put_int = [&](std::string_view key, int value) {
        mapping->find_or_insert({fabric.make_shared_string(key)}).value = int32_t{value};
    };
    put_string("message", message);
    put_string("file", location ? location->file_name : "<unknown-file>");
    put_string("function", location ? location->func_name : "");
    put_int("line", location ? location->lineno : 0);
    put_int("column", location ? location->column : 0);
    return mapping;
}

[[noreturn]] static void rethrow_with_context(const ObjectClass* prog, const uint8_t* instruction_pc,
        const lpcvm::ObjectRef& party) {
    try {
        throw;
    } catch (const lpcvm::ExceptionContext&) {
        throw;
    } catch (const std::overflow_error& error) {
        throw lpcvm::Exception(error, prog, instruction_pc, party);
    } catch (const std::runtime_error& error) {
        throw lpcvm::Exception(error, prog, instruction_pc, party);
    } catch (const std::length_error& error) {
        throw lpcvm::Exception(error, prog, instruction_pc, party);
    } catch (const std::out_of_range& error) {
        throw lpcvm::Exception(error, prog, instruction_pc, party);
    } catch (const std::invalid_argument& error) {
        throw lpcvm::Exception(error, prog, instruction_pc, party);
    } catch (const std::bad_variant_access& error) {
        throw lpcvm::Exception(error, prog, instruction_pc, party);
    }
}

lpcvm::Execution& lpcvm::Execution::with_object(LpcObjectRef object, std::size_t vbp, std::size_t mbp) {
    obj_ref_ = std::move(object);
    var0_ = vbp;
    mnt0_ = mbp;
    return *this;
}

/**
 * @brief Execution::execute() implementation (a token-threaded virtual machine)
 *
 * VM_LOOP_START and VM_LOOP_END macros are used to define the main execution loop of the VM.
 * VM_HANDLER macro is used to define the handler for each opcode.
 * VM_DISPATCH macro is used to jump to the next instruction handler.
 *
 * @param control The return stack used by the VM.
 * @param stack The data stack used by the VM.
 * @param num_args The number of arguments on the stack.
 * @return The number of return values on the stack. Arguments are popped before returning
 * as like __stdcall convention. (The calee may reuse the stack space for locals)
 */
int lpcvm::Execution::execute(ReturnStack& control, DataStack& stack, std::size_t num_args,
                              bool has_keywords) {
    Execution active = *this;
    return active.execute_impl(control, stack, num_args, has_keywords);
}

int lpcvm::Execution::execute_impl (ReturnStack& control, DataStack& stack, std::size_t num_args,
                               bool has_keywords) {
    // Policy hooks can re-enter on separate stacks while an outer LPC catch is active.
    static thread_local unsigned depth = 0;
    struct ExecutionScope {
        ExecutionScope() { ++depth; }
        ~ExecutionScope() { --depth; }
    } scope;

    // Keep the opcode address separate from pc, which advances over operands and jumps.
    const uint8_t* instruction_pc = start_;
    bool maintenance_failed = false;
    constexpr std::size_t maintenance_check_interval = 1024;
    std::size_t instructions_until_maintenance_check = maintenance_check_interval;
    const auto check_maintenance = [&] {
        if (depth == 1 && fabric_ && fabric_->maintenance_requested()) {
            maintenance_failed = true;
            fabric_->service_maintenance_request();
            maintenance_failed = false;
        }
    };
    try {
        check_maintenance();
        if (!length() || start_ >= end_) {
            stack.pop_n(num_args);
            return 0; // No bytecode to execute
        }

        auto entry_frame = control.size();
#if defined(__GNUC__) || defined(__clang__)
        #define VM_HAS_COMPUTED_GOTO 1
#else
        #define VM_HAS_COMPUTED_GOTO 0
#endif

#if VM_HAS_COMPUTED_GOTO
        // Computed goto is supported
        #define AS_LABEL(op) &&do_##op,
        #define VM_LOOP_START() \
            static const void* dispatch_table[256] = { \
                ALL_OPCODES(AS_LABEL) \
            }; \
            for (int i = Opcode::INVALID_VALUE; i < 256; ++i) { dispatch_table[i] = &&invalid_opcode; } \
            goto vm_dispatch_extended; \
        vm_dispatch: \
            VM_PERIODIC_MAINTENANCE_CHECK(); \
        vm_dispatch_extended: \
            if (pc < end_) { instruction_pc = pc; goto *dispatch_table[*pc++]; } else { pc = nullptr; goto do_F_RETURN; }
        #define VM_LOOP_END()
        #define VM_HANDLER(op) do_##op:
        #define VM_DISPATCH() \
            extended_arg = 0; \
            entry_ready = false; \
            goto vm_dispatch;
        #define VM_DISPATCH_ENTRY() \
            extended_arg = 0; \
            entry_ready = true; \
            goto vm_dispatch;
        #define VM_DISPATCH_EXTENDED() \
            goto vm_dispatch_extended;
#else
        // Computed goto is not supported, using switch-case instead
        #define VM_LOOP_START() \
            static uint8_t force_return[] = { F_RETURN, 0 }; \
            do { \
                if (pc != force_return && pc >= end_) pc = &force_return[0]; \
                if (pc != force_return) instruction_pc = pc; \
                switch (*pc++) {
        #define VM_LOOP_END() \
                default: \
                    goto invalid_opcode; \
                } \
                if (!extended_dispatch) { VM_PERIODIC_MAINTENANCE_CHECK(); } \
                if (pc >= end_) \
                    pc = &force_return[0]; \
            } while (true);
        #define VM_HANDLER(op) case op:
        #define VM_DISPATCH() \
            extended_arg = 0; \
            entry_ready = false; \
            extended_dispatch = false; \
            break;
        #define VM_DISPATCH_ENTRY() \
            extended_arg = 0; \
            entry_ready = true; \
            extended_dispatch = false; \
            break;
        #define VM_DISPATCH_EXTENDED() \
            extended_dispatch = true; \
            break;
#endif
        #define VM_PERIODIC_MAINTENANCE_CHECK() \
            if (--instructions_until_maintenance_check == 0) { \
                instructions_until_maintenance_check = maintenance_check_interval; \
                check_maintenance(); \
            }

        if (stack.size() < num_args)
            throw std::runtime_error("Not enough arguments on the stack");
        if (has_keywords && (num_args == 0 || !std::holds_alternative<LpcMappingRef>(stack.top()) ||
                             !std::get<LpcMappingRef>(stack.top())))
            throw std::runtime_error("Expected a keyword argument mapping");
        std::size_t fp = stack.size() - num_args; // frame pointer, points to the base of the current function's stack frame (first argument)
        const uint8_t *pc = start_; // program counter, points to the current instruction in the bytecode
        uint32_t extended_arg = 0; // holds the extended argument for the next opcode (CPython style)
        uint32_t oparg; // holds the extendable argument for the current opcode
        bool entry_ready = true;
#if !VM_HAS_COMPUTED_GOTO
        bool extended_dispatch = false;
#endif
        bool entry_keywords = has_keywords;
        SValue result;
        std::string string_accumulator;
        std::vector<LpcStringRef> mounts; // bound module names; acquired only at a resource call
        std::vector<std::variant<lpcvm::ObjectRef, LpcStringRef>> using_contexts;
        std::size_t using_base = 0;
        if (mnt0_ > mounts.max_size() || num_mounts_ > mounts.max_size() - mnt0_)
            throw std::length_error("Mount stack size out of range");
        mounts.resize(mnt0_ + num_mounts_);
        bool string_active = false;
        struct CatchFrame {
            const uint8_t* handler;
            std::size_t stack_size;
            std::size_t control_size;
            std::size_t fp;
            std::size_t mount_size;
            std::size_t using_size;
            std::size_t using_base;
            Execution binding;
        };
        std::vector<CatchFrame> catches;
        for (;;) {
        try {
        VM_LOOP_START()

        VM_HANDLER(F_EXTENDED_ARG) {
            extended_arg = (extended_arg << 8) | *pc++; // extended argument for the next opcode (CPython style)
            VM_DISPATCH_EXTENDED();
        }

        VM_HANDLER(F_PUSH_N) {
            oparg = (extended_arg << 8) | *pc++; // number of local variables to push onto the VM stack
            stack.push_n(oparg);
            VM_DISPATCH();
        }

        VM_HANDLER(F_POP_N) {
            oparg = (extended_arg << 8) | *pc++; // number of local variables to pop from the VM stack
            stack.pop_n(oparg);
            VM_DISPATCH();
        }

        VM_HANDLER(F_CATCH_BEGIN) {
            if (pc >= end_)
                throw std::runtime_error("Missing catch target");
            oparg = (extended_arg << 8) | *pc++;
            // Handlers must start on a complete word or at the implicit return.
            const auto remaining = static_cast<std::size_t>(end_ - pc);
            if (string_active || oparg > remaining || (pc - start_ + oparg) % 2 != 0 ||
                remaining - oparg == 1)
                throw std::runtime_error("Invalid catch target or accumulator state");
            catches.push_back({pc + oparg, stack.size(), control.size(), fp,
                               mounts.size(), using_contexts.size(), using_base, *this});
            VM_DISPATCH();
        }

        VM_HANDLER(F_CATCH_END) {
            if (pc >= end_)
                throw std::runtime_error("Missing catch end argument");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg || catches.empty() || catches.back().control_size != control.size())
                throw std::runtime_error("Invalid catch end");
            catches.pop_back();
            VM_DISPATCH();
        }

        VM_HANDLER(F_DESTRUCT) {
            if (pc >= end_)
                throw std::runtime_error("Missing destruct argument");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg)
                throw std::runtime_error("Invalid destruct argument");
            if (stack.size() <= fp)
                throw std::runtime_error("Evaluation stack underflow");
            {
                const auto* handle = std::get_if<ObjectHandle>(&stack.top());
                if (!handle)
                    throw std::runtime_error("Destruct requires an object handle");
                if (auto object = handle->lock()) {
                    auto owner = (*object)->retain_fabric();
                    if (!owner)
                        throw std::runtime_error("Destruct requires the object's runtime");
                    owner->destruct_object(*handle);
                }
            }
            stack.assign(stack.size() - 1, std::monostate{});
            VM_DISPATCH();
        }

        VM_HANDLER(F_ADJUST_ARGS) {
            if (pc >= end_)
                throw std::runtime_error("Missing argument count");
            if (!entry_ready || stack.size() < fp)
                throw std::runtime_error("Argument adjustment must be at function entry");
            oparg = (extended_arg << 8) | *pc++;
            const auto actual = stack.size() - fp;
            if (oparg & oparg::ARGS_VARARG) {
                const auto formal = oparg & ~oparg::ARGS_VARARG;
                if (formal == 0)
                    throw std::runtime_error("Vararg entry requires a final formal parameter");
                const std::size_t fixed = formal - 1;
                const auto positional = actual - (entry_keywords ? 1 : 0);
                if (positional > UINT32_MAX)
                    throw std::length_error("Too many positional arguments");
                LpcMappingRef mapping;
                if (entry_keywords) {
                    const auto* supplied = std::get_if<LpcMappingRef>(&stack.top());
                    if (!supplied || !*supplied)
                        throw std::runtime_error("Expected a keyword argument mapping");
                    mapping = *supplied;
                } else {
                    if (!fabric_)
                        throw std::runtime_error("Vararg mapping creation requires a fabric");
                    mapping = fabric_->make_container<LpcMappingRef>(positional > fixed ? positional - fixed : 0);
                }
                for (std::size_t i = fixed; i < positional; ++i) {
                    // Match integer literals: zero is signed, positive positions are unsigned.
                    const SValue key = i == 0 ? SValue(int32_t{0}) : SValue(static_cast<uint32_t>(i));
                    mapping->find_or_insert({key}).value = container_value(stack, fp + i, fabric_);
                }
                if (entry_keywords)
                    stack.pop();
                if (positional > fixed)
                    stack.pop_n(positional - fixed);
                else if (positional < fixed)
                    stack.push_n(fixed - positional);
                stack.push(mapping);
            } else if (actual < oparg)
                stack.push_n(oparg - actual);
            else if (actual > oparg)
                stack.pop_n(actual - oparg);
            VM_DISPATCH();
        }

        VM_HANDLER(F_CONST_I4) {
            oparg = (extended_arg << 8) | *pc++;
            int32_t value = prog_->const_pool()->fetch_numeric<int32_t>(oparg);
            stack.push(SValue(value));
            VM_DISPATCH();
        }

        VM_HANDLER(F_CONST_I8) {
            oparg = (extended_arg << 8) | *pc++;
            int64_t value = prog_->const_pool()->fetch_numeric<int64_t>(oparg);
            stack.push(SValue(value));
            VM_DISPATCH();
        }

        VM_HANDLER(F_CONST_U4) {
            oparg = (extended_arg << 8) | *pc++;
            uint32_t value = prog_->const_pool()->fetch_numeric<uint32_t>(oparg);
            stack.push(SValue(value));
            VM_DISPATCH();
        }

        VM_HANDLER(F_CONST_U8) {
            oparg = (extended_arg << 8) | *pc++;
            uint64_t value = prog_->const_pool()->fetch_numeric<uint64_t>(oparg);
            stack.push(SValue(value));
            VM_DISPATCH();
        }

        VM_HANDLER(F_CONST_F4) {
            oparg = (extended_arg << 8) | *pc++;
            float value = prog_->const_pool()->fetch_numeric<float>(oparg);
            stack.push(SValue(value));
            VM_DISPATCH();
        }

        VM_HANDLER(F_CONST_F8) {
            oparg = (extended_arg << 8) | *pc++;
            double value = prog_->const_pool()->fetch_numeric<double>(oparg);
            stack.push(SValue(value));
            VM_DISPATCH();
        }

        VM_HANDLER(F_CONST_STR) {
            oparg = (extended_arg << 8) | *pc++;
            if (!prog_ || !prog_->const_pool())
                throw std::runtime_error("Unable to fetch string constant without a constant pool");
            {
                auto value = prog_->const_pool()->fetch_string(oparg);
                stack.push(SValue(value));
            }
            VM_DISPATCH();
        }

        VM_HANDLER(F_LOAD_GLOBAL) {
            oparg = (extended_arg << 8) | *pc++;
            auto* object = obj_ref_ ? dynamic_cast<LpcObject*>(&*obj_ref_) : nullptr;
            if (!object || !object->program_ptr())
                throw std::runtime_error("Global variable access requires an LPC object");
            stack.push(object->variable_at(var0_ + oparg).value);
            VM_DISPATCH();
        }

        VM_HANDLER(F_STORE_GLOBAL) {
            oparg = (extended_arg << 8) | *pc++;
            auto* object = obj_ref_ ? dynamic_cast<LpcObject*>(&*obj_ref_) : nullptr;
            if (!object || !object->program_ptr())
                throw std::runtime_error("Global variable access requires an LPC object");
            if (std::holds_alternative<TemporaryString>(stack.top()) || std::holds_alternative<LpcBufferRef>(stack.top())) {
                if (!fabric_)
                    throw std::runtime_error("Unable to perform string operation without a fabric");
                object->variable_at(var0_ + oparg).value = fabric_->make_shared_string(stack.top_string());
            } else {
                object->variable_at(var0_ + oparg).value = stack.top();
            }
            VM_DISPATCH();
        }

        VM_HANDLER(F_LOAD_STATUS) {
            if (pc >= end_)
                throw std::runtime_error("Missing status slot");
            oparg = (extended_arg << 8) | *pc++;
            auto* object = obj_ref_ ? dynamic_cast<LpcObject*>(&*obj_ref_) : nullptr;
            if (!object || !object->program_ptr())
                throw std::runtime_error("Status access requires its owning object");
            bool value = false;
            if (detail::apply_object_status(value, obj_ref_, object->status_index(var0_ + oparg)) != LPCVM_APPLY_SUCCESS)
                throw std::runtime_error("Status query denied");
            stack.push(int32_t{value ? 1 : 0});
            VM_DISPATCH();
        }

        VM_HANDLER(F_STORE_STATUS) {
            if (pc >= end_)
                throw std::runtime_error("Missing status slot");
            oparg = (extended_arg << 8) | *pc++;
            auto* object = obj_ref_ ? dynamic_cast<LpcObject*>(&*obj_ref_) : nullptr;
            if (!object || !object->program_ptr())
                throw std::runtime_error("Status access requires its owning object");
            if (fp >= stack.size())
                throw std::runtime_error("Status assignment requires a value");
            const int32_t value = is_truthy(stack.top()) ? 1 : 0;
            object->set_status_at(object->status_index(var0_ + oparg), value != 0);
            stack.assign(stack.size() - 1, value);
            VM_DISPATCH();
        }

        VM_HANDLER(F_LOAD_LOCAL) {
            oparg = (extended_arg << 8) | *pc++;
            stack.push_copy(fp + oparg);
            VM_DISPATCH();
        }

        VM_HANDLER(F_STORE_LOCAL) {
            oparg = (extended_arg << 8) | *pc++;
            if (stack.empty())
                throw std::runtime_error("Evaluation stack is empty");
            stack.assign_copy(fp + oparg, stack.size() - 1);
            VM_DISPATCH();
        }

        VM_HANDLER(F_STORE_LOCAL_BUFFER) {
            oparg = (extended_arg << 8) | *pc++;
            if (!fabric_)
                throw std::runtime_error("Unable to perform string operation without a fabric");
            stack.assign_value(fp + oparg, *fabric_);
            VM_DISPATCH();
        }

        VM_HANDLER(F_UNARY_OP) {
            oparg = (extended_arg << 8) | *pc++;
            auto& value = stack.top();
            result = std::visit([&](const auto& val) -> SValue {
                using ValType = std::decay_t<decltype(val)>;
                if constexpr (std::is_same_v<ValType, LpcObject::HandleType>) {
                    if (oparg == oparg::NOT)
                        return SValue(val.expired());
                }
                if constexpr (std::is_arithmetic_v<ValType>) {
                    // INC/DEC preserve the operand type, so no typed constant is needed
                    if (oparg == oparg::INC)
                        return SValue(static_cast<ValType>(val + 1));
                    if (oparg == oparg::DEC)
                        return SValue(static_cast<ValType>(val - 1));
                }
                if constexpr (std::is_integral_v<ValType>) {
                    switch (oparg) {
                        case oparg::NOT:
                            return SValue(!val);
                        case oparg::NEG:
                            return SValue(-val);
                        case oparg::BITWISE_NOT:
                            return SValue(~val);
                        default:
                            throw std::runtime_error("Invalid unary operation");
                    }
                } else {
                    throw std::runtime_error("Unsupported unary operand type");
                }
            }, value);
            stack.assign(stack.size() - 1, result);
            VM_DISPATCH();
        }

        VM_HANDLER(F_SWAP) {
            if (pc >= end_)
                throw std::runtime_error("Missing swap argument");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg != 0)
                throw std::runtime_error("Invalid swap argument");
            if (stack.size() < fp || stack.size() - fp < 2)
                throw std::runtime_error("Evaluation stack underflow");
            stack.swap_top();
            VM_DISPATCH();
        }
        VM_HANDLER(F_BINARY_OP) {
            oparg = (extended_arg << 8) | *pc++; // fetch the binary operation code
            auto sp = stack.size();
            if (sp < 2)
                throw std::runtime_error("Evaluation stack underflow");
            auto& rhs = stack[sp - 1];
            auto& lhs = stack[sp - 2];
            if (oparg == oparg::ADD && is_string(lhs) && is_string(rhs)) {
                stack.concat_top_strings();
                VM_DISPATCH();
            }
            result = std::visit([&](const auto& lhs_value, const auto& rhs_value) -> SValue {
                using LhsType = std::decay_t<decltype(lhs_value)>;
                using RhsType = std::decay_t<decltype(rhs_value)>;
                if constexpr (std::is_arithmetic_v<LhsType> && std::is_arithmetic_v<RhsType>) {
                    if (oparg == oparg::DIV && rhs_value == 0)
                        throw std::runtime_error("Division by zero");
                }
                if constexpr (std::is_arithmetic_v<LhsType> && std::is_arithmetic_v<RhsType>) {
                    using T = typename PromotedType<LhsType, RhsType>::type;
                    const T a = static_cast<T>(lhs_value);
                    const T b = static_cast<T>(rhs_value);
                    switch (oparg) {
                        case oparg::ADD:
                            return SValue(static_cast<T>(a + b));
                        case oparg::SUB:
                            return SValue(static_cast<T>(a - b));
                        case oparg::MUL:
                            return SValue(static_cast<T>(a * b));
                        case oparg::DIV:
                            return SValue(static_cast<T>(a / b));
                        case oparg::EQUAL:
                            return SValue(a == b);
                        case oparg::NOT_EQUAL:
                            return SValue(a != b);
                        case oparg::LESS:
                            return SValue(a < b);
                        case oparg::LESS_EQUAL:
                            return SValue(a <= b);
                        case oparg::GREATER:
                            return SValue(a > b);
                        case oparg::GREATER_EQUAL:
                            return SValue(a >= b);
                        default:
                            break;
                    }
                    if constexpr (std::is_integral_v<T>) {
                        switch (oparg) {
                            case oparg::MOD:
                                return SValue(static_cast<T>(a % b));
                            case oparg::BITWISE_AND:
                                return SValue(static_cast<T>(a & b));
                            case oparg::BITWISE_OR:
                                return SValue(static_cast<T>(a | b));
                            case oparg::BITWISE_XOR:
                                return SValue(static_cast<T>(a ^ b));
                            case oparg::LSH:
                                return SValue(static_cast<LhsType>(lhs_value << rhs_value)); // shifts keep the lhs type
                            case oparg::RSH:
                                return SValue(static_cast<LhsType>(lhs_value >> rhs_value));
                            default:
                                break;
                        }
                    }
                    throw std::runtime_error("Invalid binary operation");
                }
                else if constexpr (std::is_same_v<LhsType, LpcObject::HandleType> &&
                                   std::is_same_v<RhsType, LpcObject::HandleType>) {
                    switch (oparg) {
                        case oparg::EQUAL:
                            return SValue(lhs_value == rhs_value);
                        case oparg::NOT_EQUAL:
                            return SValue(!(lhs_value == rhs_value));
                        default:
                            throw std::runtime_error("Invalid binary operation");
                    }
                }
                else {
                    throw std::runtime_error("Unsupported binary operand types");
                }
            }, lhs, rhs);
            stack.pop_n(2);
            stack.push(result);
            VM_DISPATCH();
        }

        VM_HANDLER(F_MATCH_SCALAR) {
            if (pc >= end_)
                throw std::runtime_error("Missing scalar match argument");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg > 1)
                throw std::runtime_error("Invalid scalar match argument");
            const auto count = oparg == 1 ? 1u : 2u;
            if (stack.size() < fp || stack.size() - fp < count)
                throw std::runtime_error("Evaluation stack underflow");
            const auto base = stack.size() - count;
            const auto is_scalar = [](const SValue& value) {
                return std::holds_alternative<std::monostate>(value) ||
                    std::holds_alternative<LpcObject::HandleType>(value) ||
                    std::visit([](const auto& v) {
                        return std::is_arithmetic_v<std::decay_t<decltype(v)>>;
                    }, value) || is_string(value);
            };
            if (!is_scalar(stack[base]) || (count == 2 && !is_scalar(stack[base + 1])))
                throw std::runtime_error("Scalar match does not support compound values");
            if (count == 2) {
                bool matches;
                if (is_string(stack[base]) && is_string(stack[base + 1])) {
                    matches = stack.string_at(base) == stack.string_at(base + 1);
                } else {
                    matches = std::visit([](const auto& lhs, const auto& rhs) {
                        using L = std::decay_t<decltype(lhs)>;
                        using R = std::decay_t<decltype(rhs)>;
                        if constexpr (std::is_arithmetic_v<L> && std::is_arithmetic_v<R>)
                            return match_numeric_values(lhs, rhs);
                        else if constexpr (std::is_same_v<L, LpcObject::HandleType> &&
                                           std::is_same_v<R, LpcObject::HandleType>)
                            return lhs.expired() ? rhs.expired() : !rhs.expired() && lhs == rhs;
                        else if constexpr (std::is_same_v<L, LpcObject::HandleType> &&
                                           std::is_arithmetic_v<R>)
                            return lhs.expired() && rhs == 0;
                        else if constexpr (std::is_arithmetic_v<L> &&
                                           std::is_same_v<R, LpcObject::HandleType>)
                            return lhs == 0 && rhs.expired();
                        else if constexpr (std::is_same_v<L, LpcObject::HandleType> &&
                                           std::is_same_v<R, std::monostate>)
                            return lhs.expired();
                        else if constexpr (std::is_same_v<L, std::monostate> &&
                                           std::is_same_v<R, LpcObject::HandleType>)
                            return rhs.expired();
                        else if constexpr (std::is_same_v<L, std::monostate> && std::is_arithmetic_v<R>)
                            return rhs == 0;
                        else if constexpr (std::is_arithmetic_v<L> && std::is_same_v<R, std::monostate>)
                            return lhs == 0;
                        else
                            return std::is_same_v<L, std::monostate> && std::is_same_v<R, std::monostate>;
                    }, stack[base], stack[base + 1]);
                }
                stack.pop_n(2);
                stack.push(SValue(static_cast<int32_t>(matches)));
            }
            VM_DISPATCH();
        }

        VM_HANDLER(F_STR_BEGIN)
        VM_HANDLER(F_STR_APPEND) {
            const bool begin = pc[-1] == F_STR_BEGIN;
            if (pc >= end_)
                throw std::runtime_error("Missing string accumulator argument");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg != 0)
                throw std::runtime_error("Invalid string accumulator argument");
            if (begin == string_active)
                throw std::runtime_error("Invalid string accumulator state");
            if (stack.size() <= fp)
                throw std::runtime_error("String accumulator operand underflow");
            const auto operand = stack.top_string();
            constexpr auto max = std::numeric_limits<uint32_t>::max();
            if (operand.size() > max || string_accumulator.size() > max - operand.size())
                throw std::length_error("String accumulator exceeds its representable size");
            string_accumulator.append(operand);
            stack.pop();
            string_active = true;
            VM_DISPATCH();
        }

        VM_HANDLER(F_STR_FINISH) {
            if (pc >= end_)
                throw std::runtime_error("Missing string accumulator argument");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg != 0)
                throw std::runtime_error("Invalid string accumulator argument");
            if (!string_active)
                throw std::runtime_error("String accumulator is inactive");
            stack.push_temp_string(string_accumulator);
            string_accumulator.clear();
            string_active = false;
            VM_DISPATCH();
        }

        VM_HANDLER(F_STR_FINISH_LOCAL) {
            if (pc >= end_)
                throw std::runtime_error("Missing string accumulator argument");
            oparg = (extended_arg << 8) | *pc++;
            if (!string_active)
                throw std::runtime_error("String accumulator is inactive");
            if (!fabric_)
                throw std::runtime_error("Unable to perform string operation without a fabric");
            stack.swap_into_buffer(fp + oparg, string_accumulator, *fabric_);
            string_active = false;
            stack.push_copy(fp + oparg);
            VM_DISPATCH();
        }

        VM_HANDLER(F_PUSH_SELF) {
            if (pc >= end_)
                throw std::runtime_error("Missing self argument");
            oparg = (extended_arg << 8) | *pc++;
            stack.push(lpcvm::ObjectHandle(obj_ref_)); // non-owning reference to self
            VM_DISPATCH();
        }

        VM_HANDLER(F_PUSH_FUNC) {
            oparg = (extended_arg << 8) | *pc++;
            stack.push(oparg); // push the function index onto the stack
            VM_DISPATCH();
        }

        VM_HANDLER(F_BIND_MOUNT) {
            if (pc >= end_)
                throw std::runtime_error("Missing mount slot");
            oparg = (extended_arg << 8) | *pc++;
            if (mnt0_ > mounts.size() || oparg >= mounts.size() - mnt0_)
                throw std::out_of_range("Local mount slot out of range");
            if (stack.size() <= fp || !is_string(stack.top()))
                throw std::runtime_error("Mount requires a string module name");
            if (!fabric_)
                throw std::runtime_error("Mount binding requires a fabric");
            {
                LpcStringRef name;
                if (apply_resource_mount(*fabric_, name, stack.top_string(),
                        prog_ ? prog_->source_file() : std::string_view{}, obj_ref_) != LPCVM_APPLY_SUCCESS)
                    throw std::runtime_error("Resource mount denied");
                if (name->view().empty())
                    throw std::runtime_error("Mount requires a nonempty module name");
                mounts[mnt0_ + oparg] = std::move(name);
            }
            stack.pop();
            VM_DISPATCH();
        }

        VM_HANDLER(F_LOAD_MOUNT) {
            if (pc >= end_)
                throw std::runtime_error("Missing mount slot");
            oparg = (extended_arg << 8) | *pc++;
            if (mnt0_ > mounts.size() || oparg >= mounts.size() - mnt0_)
                throw std::out_of_range("Local mount slot out of range");
            if (!mounts[mnt0_ + oparg])
                throw std::runtime_error("Local mount descriptor is unbound");
            stack.push(mounts[mnt0_ + oparg]);
            VM_DISPATCH();
        }

        VM_HANDLER(F_LOAD_GLOBAL_MOUNT) {
            if (pc >= end_)
                throw std::runtime_error("Missing global mount slot");
            oparg = (extended_arg << 8) | *pc++;
            if (!prog_)
                throw std::runtime_error("Global mount requires a program");
            const auto& mount = prog_->get_global_mount(oparg);
            if (const auto* object = std::get_if<lpcvm::ObjectRef>(&mount); object && *object)
                stack.push(*object);
            else if (const auto* name = std::get_if<LpcStringRef>(&mount); name && *name)
                stack.push(*name);
            else
                throw std::runtime_error("Global mount descriptor is unbound");
            VM_DISPATCH();
        }

        VM_HANDLER(F_ENTER_USING) {
            if (pc >= end_)
                throw std::runtime_error("Missing using operand");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg > 1)
                throw std::runtime_error("Invalid using operand");
            if (stack.size() <= fp)
                throw std::runtime_error("Using requires an object or mounted resource");

            {
                lpcvm::ObjectRef resource;
                LpcStringRef package;
                if (const auto* object = std::get_if<lpcvm::ObjectRef>(&stack.top())) {
                    resource = *object;
                } else if (const auto* handle = std::get_if<lpcvm::ObjectHandle>(&stack.top()); handle && oparg == 1) {
                    resource = handle->lock();
                } else if (oparg == 0 && is_string(stack.top())) {
                    if (!fabric_)
                        throw std::runtime_error("Using a mounted resource requires a fabric");
                    const auto name = stack.top_string();
                    if (!name.empty() && name.back() == '/' && !fabric_->find_object(name)) {
                        package = fabric_->make_shared_string(name);
                    } else if (apply_object_load(*fabric_, resource, name,
                            prog_ ? prog_->source_file() : std::string_view{}, obj_ref_) == LPCVM_APPLY_DENIED)
                        throw std::runtime_error("Object loading denied");
                    if (!package && !resource)
                        throw std::runtime_error("Module not found: " + std::string(name));
                } else {
                    throw std::runtime_error("Using requires an object or mounted resource");
                }

                if (package) {
                    using_contexts.emplace_back(std::move(package));
                } else {
                    if (!resource)
                        throw std::runtime_error("Using resource is null");
                    if (oparg == 0 && !dynamic_cast<NativeModule*>(&*resource) &&
                        !dynamic_cast<LpcObject*>(&*resource))
                        throw std::runtime_error("Using resource is not a module");
                    using_contexts.emplace_back(std::move(resource));
                }
                stack.pop();
            }
            VM_DISPATCH();
        }

        VM_HANDLER(F_EXIT_USING) {
            if (pc >= end_)
                throw std::runtime_error("Missing using operand");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg != 0)
                throw std::runtime_error("Invalid using operand");
            if (using_contexts.size() <= using_base)
                throw std::runtime_error("Using context stack underflow");
            using_contexts.pop_back();
            VM_DISPATCH();
        }

        VM_HANDLER(F_LOAD_USING) {
            if (pc >= end_)
                throw std::runtime_error("Missing using operand");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg != 0)
                throw std::runtime_error("Invalid using operand");
            if (using_contexts.size() <= using_base)
                throw std::runtime_error("No active using context");
            std::visit([&stack](const auto& context) { stack.push(context); }, using_contexts.back());
            VM_DISPATCH();
        }

        VM_HANDLER(F_CLONE_PACKAGE) {
            if (string_active)
                throw std::runtime_error("Cannot clone with an active string accumulator");
            if (pc >= end_)
                throw std::runtime_error("Missing object initializer count");
            oparg = (extended_arg << 8) | *pc++;
            if (fp > stack.size() || stack.size() - fp < 2 ||
                oparg > (stack.size() - fp - 2) / 2)
                throw std::runtime_error("Invalid object initializer count");
            if (!fabric_)
                throw std::runtime_error("Cloning a package member requires a fabric");
            {
                const auto base = stack.size() - 2 - static_cast<std::size_t>(oparg) * 2;
                if (!is_string(stack[base + 1]))
                    throw std::runtime_error("New requires a package member name");
                const std::string member(stack.string_at(base + 1));
                if (member.empty() || member == "." || member == ".." ||
                    member.find_first_of("/\\") != std::string::npos ||
                    member.find('\0') != std::string::npos)
                    throw std::runtime_error("Invalid package member name");
                ObjectRef native_package;
                if (const auto* object = std::get_if<ObjectRef>(&stack[base]))
                    native_package = *object;
                else if (is_string(stack[base]))
                    native_package = fabric_->find_object(stack.string_at(base)).lock();
                else
                    throw std::runtime_error("New requires a package name or object");
                if (oparg > static_cast<uint32_t>(std::numeric_limits<int>::max()))
                    throw std::length_error("Too many object initializers");
                bool saw_keyword = false;
                std::size_t keyword_count = 0;
                std::set<std::string> keywords;
                for (std::size_t i = 0; i < oparg; ++i) {
                    const auto slot = base + 2 + i * 2;
                    if (std::holds_alternative<std::monostate>(stack[slot])) {
                        if (saw_keyword)
                            throw std::runtime_error("Positional initializer after keyword initializer");
                    } else {
                        if (!is_string(stack[slot]))
                            throw std::runtime_error("Object initializer name must be a string");
                        saw_keyword = true;
                        if (!keywords.emplace(stack.string_at(slot)).second)
                            throw std::runtime_error("Duplicate object initializer");
                        ++keyword_count;
                    }
                }

                ObjectHandle clone_handle;
                if (native_package) {
                    const auto package_fabric = native_package->retain_fabric();
                    if (!package_fabric)
                        throw std::runtime_error("Package requires a live fabric");
                    const auto identity = package_fabric->make_shared_string(member);
                    lpcvm::DataStack factory_stack;
                    lpcvm::ReturnStack factory_control;
                    const int count = native_package->clone_prototype(
                        &*identity, &factory_stack, &factory_control);
                    if (count == -1)
                        throw std::runtime_error("Package prototype not found: " + member);
                    if (count != 1 || factory_stack.size() != 1 || !factory_control.empty())
                        throw std::runtime_error("Invalid prototype factory stack result");
                    const auto* handle = std::get_if<ObjectHandle>(&factory_stack.top());
                    const auto clone = handle ? handle->lock() : std::nullopt;
                    if (!clone || (*clone)->retain_fabric() != package_fabric || (*clone)->name().empty() ||
                        !(package_fabric->find_object((*clone)->name()) == *handle))
                        throw std::runtime_error("Prototype factory must return a registered object handle");
                    clone_handle = *handle;
                } else {
                    if (!is_string(stack[base]))
                        throw std::runtime_error("New requires a filesystem package name");
                    const std::string package(stack.string_at(base));
                    if (package.empty() || package.back() != '/' || package.find('\0') != std::string::npos)
                        throw std::runtime_error("New requires a filesystem package path ending in '/'");
                    const auto source = fabric_->file_search(member + ".lpc", {PathType(package)});
                    if (!source)
                        throw std::runtime_error("Package member not found: " + package + member);
                    auto key = *source;
                    key.replace_extension();
                    ObjectRef blueprint;
                    const auto result = apply_object_load(*fabric_, blueprint, key.generic_string(),
                        prog_ ? prog_->source_file() : std::string_view{}, obj_ref_, &*source);
                    if (result == LPCVM_APPLY_DENIED)
                        throw std::runtime_error("Object loading denied");
                    auto* source_object = blueprint ? dynamic_cast<LpcObject*>(&*blueprint) : nullptr;
                    if (!source_object || !source_object->program())
                        throw std::runtime_error("Package member is not an LPC blueprint: " + key.generic_string());

                    const auto clone = fabric_->clone_object(ObjectHandle(blueprint));
                    const auto cloned = clone.lock();
                    auto* object = cloned ? dynamic_cast<LpcObject*>(&**cloned) : nullptr;
                    if (!object || object->program() != source_object->program())
                        throw std::runtime_error("Fabric failed to clone package blueprint");
                    clone_handle = clone;
                }

                const auto cloned = clone_handle.lock();
                if (!cloned)
                    throw std::runtime_error("Newly constructed object expired");
                const auto object_fabric = (*cloned)->retain_fabric();
                if (!object_fabric)
                    throw std::runtime_error("Newly constructed object requires a live fabric");
                try {
                    lpcvm::DataStack create_args;
                    LpcMappingRef keyword_args;
                    for (std::size_t i = 0; i < oparg; ++i) {
                        const auto key_slot = base + 2 + i * 2;
                        auto value = container_value(stack, key_slot + 1, object_fabric);
                        if (std::holds_alternative<std::monostate>(stack[key_slot])) {
                            create_args.push(value);
                        } else {
                            if (!keyword_args)
                                keyword_args = object_fabric->make_container<LpcMappingRef>(keyword_count);
                            const auto key = object_fabric->make_shared_string(stack.string_at(key_slot));
                            keyword_args->find_or_insert({key}).value = std::move(value);
                        }
                    }
                    const bool has_keywords = static_cast<bool>(keyword_args);
                    if (has_keywords)
                        create_args.push(keyword_args);
                    if (create_args.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
                        throw std::length_error("Too many create arguments");
                    const auto create_name = object_fabric->make_shared_string("create");
                    lpcvm::ReturnStack create_control;
                    const auto create_arg_count = create_args.size();
                    const int result = (*cloned)->call_method(&*create_name, &create_args,
                        &create_control, static_cast<int>(create_arg_count), has_keywords);
                    if (result == -1) {
                        if (create_args.size() != create_arg_count || !create_control.empty())
                            throw std::runtime_error("Missing create method modified its call state");
                        throw std::runtime_error("Cloned object has no public create method");
                    } else if (result < 0 || result > 1 ||
                               create_args.size() != static_cast<std::size_t>(result) ||
                               !create_control.empty()) {
                        throw std::runtime_error("Invalid create method stack result");
                    }
                    stack.pop_n(2 + static_cast<std::size_t>(oparg) * 2);
                    stack.push(clone_handle);
                } catch (...) {
                    object_fabric->destruct_object(clone_handle);
                    throw;
                }
            }
            VM_DISPATCH();
        }

        VM_HANDLER(F_QUERY_STATUS)
        VM_HANDLER(F_QUERY_MODULE_STATUS) {
            if (pc >= end_)
                throw std::runtime_error("Missing status query operand");
            oparg = (extended_arg << 8) | *pc++;
            if (!prog_ || !prog_->const_pool() || fp > stack.size() || stack.size() - fp < 1)
                throw std::runtime_error("Invalid status query operands");
            {
                const bool module = *instruction_pc == F_QUERY_MODULE_STATUS;
                if (oparg >= ConstPool::STRING_REF_INDEX_MASK)
                    throw std::runtime_error("Invalid status query name");
                const auto base = stack.size() - 1;
                ObjectRef object;
                if (const auto* ref = std::get_if<ObjectRef>(&stack[base])) {
                    object = *ref;
                } else if (!module) {
                    if (const auto* handle = std::get_if<ObjectHandle>(&stack[base]))
                        object = handle->lock();
                } else if (is_string(stack[base])) {
                    if (!fabric_)
                        throw std::runtime_error("Module status query requires a fabric");
                    if (apply_object_load(*fabric_, object, stack.string_at(base),
                            prog_ ? prog_->source_file() : std::string_view{}, obj_ref_) == LPCVM_APPLY_DENIED)
                        throw std::runtime_error("Object loading denied");
                    if (!object)
                        throw std::runtime_error("Module not found: " + std::string(stack.string_at(base)));
                } else {
                    throw std::runtime_error("Module status query requires a module name or object");
                }
                if (!object)
                    throw std::runtime_error("Status query requires a live object");
                auto* lpc_object = dynamic_cast<LpcObject*>(&*object);
                if (module && !lpc_object && !dynamic_cast<NativeModule*>(&*object))
                    throw std::runtime_error("Resource is not a module");
                const auto name = prog_->const_pool()->fetch_string(oparg | ConstPool::STRING_REF_MARKER);
                const auto queried = detail::query_object_status(object, &*name);
                if (!queried)
                    throw std::runtime_error("Remote status not found: " + std::string(name->view()));
                const int32_t result = *queried ? 1 : 0;
                stack.pop();
                stack.push(result);
            }
            VM_DISPATCH();
        }

        VM_HANDLER(F_CALL_MODULE) {
            if (string_active)
                throw std::runtime_error("Cannot call with an active string accumulator");
            if (pc >= end_)
                throw std::runtime_error("Missing module call argument count");
            oparg = (extended_arg << 8) | *pc++;
            entry_keywords = (oparg & oparg::CALL_KEYWORDS) != 0;
            oparg &= ~oparg::CALL_KEYWORDS;
            if (oparg < 2 || fp > stack.size() || oparg > stack.size() - fp ||
                oparg - 2 > static_cast<uint32_t>(std::numeric_limits<int>::max()))
                throw std::runtime_error("Invalid module call argument count");
            if (!fabric_)
                throw std::runtime_error("Module call requires a fabric");
            entry_ready = false;
            { // Release acquired resources before computed-goto dispatch, also on exceptions.
                if (entry_keywords && (oparg < 3 || !std::holds_alternative<LpcMappingRef>(stack.top()) ||
                        !std::get<LpcMappingRef>(stack.top())))
                    throw std::runtime_error("Expected a keyword argument mapping");
                const auto base = stack.size() - oparg;
                if (!is_string(stack[base + 1]))
                    throw std::runtime_error("Module call requires a method name");
                lpcvm::ObjectRef resource;
                if (const auto* object = std::get_if<lpcvm::ObjectRef>(&stack[base])) {
                    resource = *object;
                } else if (is_string(stack[base])) {
                    if (apply_object_load(*fabric_, resource, stack.string_at(base),
                            prog_ ? prog_->source_file() : std::string_view{}, obj_ref_) == LPCVM_APPLY_DENIED)
                        throw std::runtime_error("Object loading denied");
                    if (!resource)
                        throw std::runtime_error("Module not found: " + std::string(stack.string_at(base)));
                } else {
                    throw std::runtime_error("Module call requires a module name or object");
                }
                if (!resource)
                    throw std::runtime_error("Module is null");
                if (auto* target = dynamic_cast<LpcObject*>(&*resource)) {
                    if (!target->program()) throw std::runtime_error("Module has no LPC program");
                    entry_ready = true;
                    const auto method_name = stack.string_at(base + 1);
                    Execution callee(target->retain_fabric());
                    if (!callee.fabric_)
                        throw std::runtime_error("Remote call requires a live fabric");
                    if (!callee.fabric_->lookup_lpc_method(target->program(), method_name, callee))
                        throw std::runtime_error("Remote method not found: " + std::string(method_name));
                    callee.obj_ref_ = resource;
                    const auto mount_base = mounts.size();
                    if (callee.num_mounts_ > mounts.max_size() - mount_base)
                        throw std::length_error("Mount stack size out of range");
                    mounts.resize(mount_base + callee.num_mounts_);
                    control.push(pc, fp, var0_, mnt0_, start_, end_, obj_ref_, using_base,
                                 prog_, fabric_, 2);
                    using_base = using_contexts.size();
                    mnt0_ = mount_base;
                    fp = base + 2;
                    pc = start_ = callee.start_;
                    end_ = callee.end_;
                    prog_ = callee.prog_;
                    var0_ = callee.var0_;
                    fabric_ = std::move(callee.fabric_);
                    obj_ref_ = std::move(callee.obj_ref_);
                } else {
                    auto* module = dynamic_cast<NativeModule*>(&*resource);
                    if (!module)
                        throw std::runtime_error("Resource is not a native module");
                    const auto module_fabric = module->retain_fabric();
                    if (!module_fabric)
                        throw std::runtime_error("Module requires a live fabric");
                    const auto method = module_fabric->make_shared_string(stack.string_at(base + 1));
                    const auto frames = control.size();
                    const int count = module->call_method(&*method, &stack, &control,
                                                          static_cast<int>(oparg - 2), entry_keywords);
                    if (count == -1)
                        throw std::runtime_error("Module method not found: " + std::string(method->view()));
                    if (count < 0 || count > 1 || stack.size() != base + 2 + static_cast<std::size_t>(count) || control.size() != frames)
                        throw std::runtime_error("Invalid module method stack result");
                    stack.pop_i(base, 2); // remove descriptor and method, preserving the result
                    if (count == 0)
                        stack.push_n(1); // native void is a single LPC expression value
                }
            }
            if (entry_ready) { VM_DISPATCH_ENTRY(); }
            VM_DISPATCH();
        }

        VM_HANDLER(F_CALL_OTHER) {
            if (string_active)
                throw std::runtime_error("Cannot call with an active string accumulator");
            if (pc >= end_)
                throw std::runtime_error("Missing remote call argument count");
            oparg = (extended_arg << 8) | *pc++;
            entry_keywords = (oparg & oparg::CALL_KEYWORDS) != 0;
            oparg &= ~oparg::CALL_KEYWORDS;
            if (oparg < 2 || fp > stack.size() || oparg > stack.size() - fp ||
                (entry_keywords && oparg < 3) ||
                oparg - 2 > static_cast<uint32_t>(std::numeric_limits<int>::max()))
                throw std::runtime_error("Invalid remote call argument count");
            entry_ready = false;
            {
                if (entry_keywords) {
                    const auto* mapping = std::get_if<LpcMappingRef>(&stack.top());
                    if (!mapping || !*mapping)
                        throw std::runtime_error("Expected a keyword argument mapping");
                }
                const auto base = stack.size() - oparg;
                ObjectRef object;
                if (const auto* reference = std::get_if<ObjectRef>(&stack[base]))
                    object = *reference;
                else if (const auto* handle = std::get_if<ObjectHandle>(&stack[base]))
                    object = handle->lock();
                if (!object)
                    throw std::runtime_error("Remote call requires a live object");
                auto* target = dynamic_cast<LpcObject*>(&*object);
                const auto* name = std::get_if<LpcStringRef>(&stack[base + 1]);
                if (!name || !*name)
                    throw std::runtime_error("Remote call requires a shared method name");
                if (!target) {
                    const auto receiver_fabric = object->retain_fabric();
                    if (!receiver_fabric)
                        throw std::runtime_error("Remote call requires a live fabric");
                    const auto method = receiver_fabric->make_shared_string((*name)->view());
                    const auto frames = control.size();
                    const auto count = object->call_method(&*method, &stack, &control,
                        static_cast<int>(oparg - 2), entry_keywords);
                    if (count == -1)
                        throw std::runtime_error("Remote method not found: " + std::string(method->view()));
                    if (count < 0 || count > 1 || stack.size() != base + 2 + static_cast<std::size_t>(count) ||
                        control.size() != frames)
                        throw std::runtime_error("Invalid remote method stack result");
                    stack.pop_i(base, 2);
                    if (count == 0)
                        stack.push_n(1);
                } else {
                    if (!target->program())
                        throw std::runtime_error("Remote call requires an LPC program");
                    Execution callee(target->retain_fabric());
                    if (!callee.fabric_)
                        throw std::runtime_error("Remote call requires a live fabric");
                    if (!callee.fabric_->lookup_lpc_method(target->program(), (*name)->view(), callee))
                        throw std::runtime_error("Remote method not found: " + std::string((*name)->view()));
                    callee.obj_ref_ = std::move(object);
                    const auto mount_base = mounts.size();
                    if (callee.num_mounts_ > mounts.max_size() - mount_base)
                        throw std::length_error("Mount stack size out of range");
                    mounts.resize(mount_base + callee.num_mounts_);
                    control.push(pc, fp, var0_, mnt0_, start_, end_, obj_ref_, using_base,
                                 prog_, fabric_, 2);
                    using_base = using_contexts.size();
                    mnt0_ = mount_base;
                    fp = base + 2;
                    pc = start_ = callee.start_;
                    end_ = callee.end_;
                    prog_ = callee.prog_;
                    var0_ = callee.var0_;
                    fabric_ = std::move(callee.fabric_);
                    obj_ref_ = std::move(callee.obj_ref_);
                    entry_ready = true;
                }
            }
            if (entry_ready) { VM_DISPATCH_ENTRY(); }
            VM_DISPATCH();
        }

        VM_HANDLER(F_CALL) {
            if (string_active)
                throw std::runtime_error("Cannot call with an active string accumulator");
            if (pc >= end_)
                throw std::runtime_error("Missing call argument count");
            oparg = (extended_arg << 8) | *pc++; // func_index + arguments, with optional keyword flag
            entry_keywords = (oparg & oparg::CALL_KEYWORDS) != 0;
            oparg &= ~oparg::CALL_KEYWORDS;
            if (oparg < 1 || oparg > stack.size() || (entry_keywords && oparg < 2))
                throw std::runtime_error("Invalid call argument count");
            if (entry_keywords) {
                const auto* mapping = std::get_if<LpcMappingRef>(&stack.top());
                if (!mapping || !*mapping)
                    throw std::runtime_error("Expected a keyword argument mapping");
            }
            auto func_index = std::get<uint32_t>(stack[stack.size() - oparg]);
            if (!prog_)
                throw std::runtime_error("Function call requires a program");
            auto binding = prog_->get_method(func_index);
            const auto* callee_program = prog_;
            std::size_t variable_base = 0;
            if (binding.inheriting != -1) {
                if (binding.inheriting < 0)
                    throw std::runtime_error("Invalid inheritance path");
                const auto& path = prog_->get_inheritance_path(static_cast<std::size_t>(binding.inheriting));
                if (!path.parent || path.variable_base < 0)
                    throw std::runtime_error("Inheritance has not been resolved");
                variable_base = static_cast<std::size_t>(path.variable_base);
                callee_program = path.parent.get();
            }
            const auto mount_base = mounts.size();
            if (binding.num_mounts > mounts.max_size() - mount_base)
                throw std::length_error("Mount stack size out of range");
            mounts.resize(mount_base + binding.num_mounts);
            control.push(pc, fp, var0_, mnt0_, start_, end_, obj_ref_, using_base,
                         prog_, fabric_);
            using_base = using_contexts.size();
            mnt0_ = mount_base;
            fp = stack.size() - oparg + 1; // set the frame pointer for the new function call (fp -> first argument)
            var0_ += variable_base;
            prog_ = callee_program;
            pc = start_ = prog_->bytecode() + binding.bytecode_offset;
            end_ = start_ + binding.bytecode_length;
            VM_DISPATCH_ENTRY();
        }

        VM_HANDLER(F_JUMP) {
            oparg = (extended_arg << 8) | *pc++;
            pc += static_cast<int32_t>(oparg);
            if (pc < start_ || pc > end_)
                throw std::runtime_error("Jump target out of bounds");
            VM_DISPATCH();
        }

        VM_HANDLER(F_JUMP_IF_FALSE) {
            oparg = (extended_arg << 8) | *pc++;
            bool truth = is_truthy(stack.top());
            stack.pop();
            if (!truth) {
                pc += static_cast<int32_t>(oparg);
                if (pc < start_ || pc > end_)
                    throw std::runtime_error("Jump target out of bounds");
            }
            VM_DISPATCH();
        }

        VM_HANDLER(F_JUMP_IF_FALSE_OR_POP)
        VM_HANDLER(F_JUMP_IF_TRUE_OR_POP) {
            const bool jump_if_true = (pc[-1] == F_JUMP_IF_TRUE_OR_POP);
            oparg = (extended_arg << 8) | *pc++;
            bool truth = is_truthy(stack[stack.size() - 1]);
            if (truth == jump_if_true) {
                pc += static_cast<int32_t>(oparg); // keep the value on the stack as the result
                if (pc < start_ || pc > end_)
                    throw std::runtime_error("Jump target out of bounds");
            }
            else
                stack.pop();
            VM_DISPATCH();
        }

        VM_HANDLER(F_RETURN) {
            if (string_active)
                throw std::runtime_error("Cannot return with an active string accumulator");
            oparg = pc ? (extended_arg << 8) | *pc++ : 0; // number of return values on the stack
            while (!catches.empty() && catches.back().control_size == control.size())
                catches.pop_back();
            if (oparg > stack.size() || stack.size() - oparg < fp)
                throw std::runtime_error("Stack underflow on return");
            if (control.size() > entry_frame) {
                const auto slots = control.top().call_slots;
                if (fp < slots)
                    throw std::runtime_error("Invalid call frame");
                if (slots == 2 && oparg > 1)
                    throw std::runtime_error("Invalid remote method result count");
                fp -= slots;
            }
            stack.pop_i(fp, stack.size() - oparg - fp); // clean up the stack for the current frame

            mounts.resize(mnt0_); // release this call's lexical mount descriptors
            using_contexts.resize(using_base); // release this call's lexical using contexts
            if (control.size() == entry_frame) {
                // we are done with the VM execution, now return to C++ caller.
                VM_PERIODIC_MAINTENANCE_CHECK();
                return oparg;
            }
            pc = control.top().pc;
            fp = control.top().fp;
            var0_ = control.top().vbp;
            mnt0_ = control.top().mbp;
            using_base = control.top().ubp;
            start_ = control.top().start;
            end_ = control.top().end;
            if (oparg == 0)
                stack.push_n(1);
            obj_ref_ = control.top().obj;
            prog_ = control.top().prog;
            fabric_ = control.top().fabric;
            control.pop();
            VM_DISPATCH();
        }

        VM_HANDLER(F_COPY) {
            if (pc >= end_)
                throw std::runtime_error("Missing copy argument");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg >= stack.size() - fp)
                throw std::runtime_error("Evaluation stack underflow");
            stack.push_copy(stack.size() - 1 - oparg);
            VM_DISPATCH();
        }

        VM_HANDLER(F_ROTATE) {
            if (pc >= end_)
                throw std::runtime_error("Missing rotation argument");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg > stack.size() - fp)
                throw std::runtime_error("Evaluation stack underflow");
            stack.rotate_top(oparg);
            VM_DISPATCH();
        }

        VM_HANDLER(F_LOAD_INDEX)
        VM_HANDLER(F_STORE_INDEX) {
            const bool store = pc[-1] == F_STORE_INDEX;
            if (pc >= end_)
                throw std::runtime_error("Missing index argument");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg > (store ? 0u : 1u))
                throw std::runtime_error("Invalid index argument");
            const std::size_t count = store ? 3 : 2;
            if (stack.size() - fp < count)
                throw std::runtime_error("Evaluation stack underflow");
            const auto base = stack.size() - count;
            { // Release owning references before computed-goto dispatch.
                SValue value;
                if (const auto* ref = std::get_if<LpcArrayRef>(&stack[base]); ref && *ref) {
                    const auto array = *ref; // retain across self-replacement
                    const auto index = array_index(stack[base + 1], array->size());
                    if (store)
                        (*array)[index].value = container_value(stack, base + 2, fabric_);
                    else
                        value = (*array)[index].value;
                } else if (const auto* ref = std::get_if<LpcMappingRef>(&stack[base]); ref && *ref) {
                    const auto mapping = *ref;
                    const svalue_t key{container_value(stack, base + 1, fabric_)};
                    if (store) {
                        // Materialize before inserting so a failed conversion cannot add a key.
                        const auto assigned = container_value(stack, base + 2, fabric_);
                        mapping->find_or_insert(key).value = assigned;
                    } else if (const auto* entry = mapping->find(key)) {
                        value = entry->value;
                    }
                } else {
                    throw std::runtime_error("Indexing requires an array or mapping");
                }
                if (store) {
                    stack.pop_i(base, 2); // leave the assignment result, including temporary strings
                } else {
                    if (oparg == 0)
                        stack.pop_n(2);
                    stack.push(value);
                }
            }
            VM_DISPATCH();
        }

        VM_HANDLER(F_AGGREGATE_ARRAY) {
            if (pc >= end_)
                throw std::runtime_error("Missing array size argument");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg > stack.size() - fp)
                throw std::runtime_error("Evaluation stack underflow");
            if (!fabric_)
                throw std::runtime_error("Array creation requires a fabric");
            { // Release the construction reference before dispatch.
                auto array = fabric_->make_container<LpcArrayRef>(oparg);
                const auto base = stack.size() - oparg;
                for (std::size_t i = 0; i < oparg; ++i)
                    (*array)[i].value = container_value(stack, base + i, fabric_);
                stack.pop_n(oparg);
                stack.push(array);
            }
            VM_DISPATCH();
        }

        VM_HANDLER(F_ARRAY_APPEND) {
            if (pc >= end_)
                throw std::runtime_error("Missing array append argument");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg != 0)
                throw std::runtime_error("Invalid array append argument");
            if (stack.size() < fp || stack.size() - fp < 2)
                throw std::runtime_error("Evaluation stack underflow");
            {
                const auto base = stack.size() - 2;
                const auto* array = std::get_if<LpcArrayRef>(&stack[base]);
                if (!array || !*array)
                    throw std::runtime_error("Array append requires an array");
                (*array)->append({container_value(stack, base + 1, fabric_)});
                stack.pop_n(2);
            }
            VM_DISPATCH();
        }

        VM_HANDLER(F_AGGREGATE_MAPPING) {
            if (pc >= end_)
                throw std::runtime_error("Missing mapping size argument");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg > (stack.size() - fp) / 2)
                throw std::runtime_error("Evaluation stack underflow");
            if (!fabric_)
                throw std::runtime_error("Mapping creation requires a fabric");
            { // Release the construction reference before dispatch.
                auto mapping = fabric_->make_container<LpcMappingRef>(oparg);
                const auto base = stack.size() - static_cast<std::size_t>(oparg) * 2;
                for (std::size_t i = 0; i < oparg; ++i) {
                    const auto key = container_value(stack, base + i * 2, fabric_);
                    mapping->find_or_insert({key}).value =
                        container_value(stack, base + i * 2 + 1, fabric_);
                }
                stack.pop_n(static_cast<std::size_t>(oparg) * 2);
                stack.push(mapping);
            }
            VM_DISPATCH();
        }

        VM_HANDLER(F_ITER_INIT)
        VM_HANDLER(F_ITER_INIT_SINGLE) {
            const bool single_target = pc[-1] == F_ITER_INIT_SINGLE;
            if (pc >= end_)
                throw std::runtime_error("Missing iteration slot");
            oparg = (extended_arg << 8) | *pc++;
            if (fp > stack.size() || oparg > stack.size() - fp ||
                stack.size() - fp - oparg < 6)
                throw std::runtime_error("Invalid iteration slots");
            {
                const auto base = fp + oparg;
                const auto* array = std::get_if<LpcArrayRef>(&stack[base]);
                const auto* mapping = std::get_if<LpcMappingRef>(&stack[base]);
                const auto* object = std::get_if<lpcvm::ObjectHandle>(&stack[base]);
                SValue cursor = uint64_t{0};
                uint64_t generation = 0;
                if (array && *array) {
                    stack.assign(base + 1, std::monostate{});
                } else if (mapping && *mapping) {
                    if (!fabric_)
                        throw std::runtime_error("Mapping iteration requires a fabric");
                    auto visited = fabric_->make_container<LpcMappingRef>(0);
                    stack.assign(base + 1, visited);
                } else if (object) {
                    if (!single_target)
                        throw std::runtime_error("Object iteration requires one target");
                    cursor = lpcvm::ObjectHandle{};
                    if (const auto environment = object->lock()) {
                        if (!fabric_)
                            throw std::runtime_error("Object iteration requires a fabric");
                        auto visited = fabric_->make_container<LpcMappingRef>(0);
                        stack.assign(base + 1, visited);
                        cursor = (*environment)->get_first_inventory();
                        generation = (*environment)->inventory_generation();
                    } else {
                        stack.assign(base + 1, std::monostate{});
                    }
                } else {
                    throw std::runtime_error("Iteration requires an array, mapping, or object");
                }
                stack.assign(base + 2, cursor);
                stack.assign(base + 3, generation);
                stack.assign(base + 4, std::monostate{});
                stack.assign(base + 5, std::monostate{});
            }
            VM_DISPATCH();
        }

        VM_HANDLER(F_ITER_NEXT) {
            if (pc >= end_)
                throw std::runtime_error("Missing iteration slot");
            oparg = (extended_arg << 8) | *pc++;
            if (fp > stack.size() || oparg > stack.size() - fp ||
                stack.size() - fp - oparg < 6)
                throw std::runtime_error("Invalid iteration slots");
            {
                const auto base = fp + oparg;
                SValue key, value;
                bool found = false;
                if (const auto* ref = std::get_if<LpcArrayRef>(&stack[base]); ref && *ref) {
                    const auto* cursor = std::get_if<uint64_t>(&stack[base + 2]);
                    if (!cursor)
                        throw std::runtime_error("Invalid array iteration state");
                    if (*cursor < (*ref)->size()) {
                        const auto index = static_cast<uint32_t>(*cursor);
                        key = index == 0 ? SValue(int32_t{0}) : SValue(index);
                        value = (**ref)[index].value;
                        stack.assign(base + 2, *cursor + 1);
                        found = true;
                    }
                } else if (const auto* ref = std::get_if<LpcMappingRef>(&stack[base]); ref && *ref) {
                    const auto* visited = std::get_if<LpcMappingRef>(&stack[base + 1]);
                    const auto* cursor = std::get_if<uint64_t>(&stack[base + 2]);
                    const auto* generation = std::get_if<uint64_t>(&stack[base + 3]);
                    if (!visited || !*visited || !cursor || !generation)
                        throw std::runtime_error("Invalid mapping iteration state");
                    const auto start = *generation == (*ref)->removal_generation() ? *cursor : 0;
                    const auto current_generation = (*ref)->removal_generation();
                    uint64_t next = start;
                    for (std::size_t i = start; i < (*ref)->size(); ++i) {
                        const auto& entry = (*ref)->entry_at(i);
                        next = i + 1;
                        if (!(*visited)->find({entry.first})) {
                            key = entry.first;
                            value = entry.second.value;
                            (*visited)->find_or_insert({key});
                            found = true;
                            break;
                        }
                    }
                    stack.assign(base + 2, next);
                    stack.assign(base + 3, current_generation);
                } else if (const auto* ref = std::get_if<lpcvm::ObjectHandle>(&stack[base])) {
                    found = next_inventory_iteration(stack, base, *ref, value);
                } else {
                    throw std::runtime_error("Iteration requires an array, mapping, or object");
                }
                if (found) {
                    stack.assign(base + 4, key);
                    stack.assign(base + 5, value);
                }
                stack.push(uint32_t{found ? 1u : 0u});
            }
            VM_DISPATCH();
        }

        VM_HANDLER(F_ENVIRONMENT) {
            if (pc >= end_)
                throw std::runtime_error("Missing environment argument");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg)
                throw std::runtime_error("Invalid environment argument");
            if (stack.size() <= fp)
                throw std::runtime_error("Evaluation stack underflow");
            read_environment(stack);
            VM_DISPATCH();
        }

        VM_HANDLER(F_CONTAINS)
        VM_HANDLER(F_MOVE_OBJECT) {
            const bool move = pc[-1] == F_MOVE_OBJECT;
            if (pc >= end_)
                throw std::runtime_error("Missing containment argument");
            oparg = (extended_arg << 8) | *pc++;
            if (oparg)
                throw std::runtime_error("Invalid containment argument");
            if (stack.size() < fp || stack.size() - fp < 2)
                throw std::runtime_error("Evaluation stack underflow");
            execute_containment(stack, move);
            VM_DISPATCH();
        }

        VM_LOOP_END()
        return 0;

    invalid_opcode:
        throw std::runtime_error("Invalid opcode");

        } catch (...) {
            if (maintenance_failed)
                throw;
            if (catches.empty())
                throw;
            auto frame = std::move(catches.back());
            catches.pop_back();
            if (stack.size() < frame.stack_size || control.size() < frame.control_size)
                throw;
            auto result_fabric = frame.binding.fabric_;
            if (!result_fabric)
                result_fabric = std::make_shared<ManagedRuntime>();
            auto mapping = exception_mapping(*result_fabric, prog_, instruction_pc);
            stack.pop_n(stack.size() - frame.stack_size);
            while (control.size() > frame.control_size)
                control.pop();
            mounts.resize(frame.mount_size);
            using_contexts.resize(frame.using_size);
            using_base = frame.using_base;
            fp = frame.fp;
            *this = std::move(frame.binding);
            pc = frame.handler;
            instruction_pc = pc;
            string_accumulator.clear();
            string_active = false;
            extended_arg = 0;
            entry_ready = false;
            stack.push(mapping);
        }
        }

    } catch (const std::bad_alloc&) {
        throw;
    } catch (...) {
        if (maintenance_failed)
            throw;
        if (depth == 1 && fabric_ && fabric_->get_master()) {
            try {
                auto party = obj_ref_;
                auto error = exception_mapping(*fabric_, prog_, instruction_pc, &party);
                apply_uncaught_exception(*fabric_, error, party);
            } catch (...) {
                // Diagnostic allocation can fail. Preserve the original failure.
            }
        }
        rethrow_with_context(prog_, instruction_pc, obj_ref_);
    }

#undef VM_LOOP_START
#undef VM_LOOP_END
#undef VM_HANDLER
#undef VM_DISPATCH
#undef VM_DISPATCH_ENTRY
#undef VM_DISPATCH_EXTENDED
#undef VM_PERIODIC_MAINTENANCE_CHECK
#undef VM_HAS_COMPUTED_GOTO
} // Execution::execute()
