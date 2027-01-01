// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>

#pragma once
#include <cstdint>
#include <algorithm>
#include <limits>
#include <memory>
#include <stdexcept>
#include "lpc_types.hpp"
#include "fabric.hpp"
#include "object_state.hpp"
#include "vm_svalue.hpp"

namespace lpcvm {

class DataStack {
public:
    DataStack() = default;
    DataStack(DataStack&& other) = delete; // prevent move construction
    DataStack(const DataStack& other) = delete; // prevent copy construction

    const SValue& operator[](std::size_t index) const {
        if (index >= stack_.size()) {
            throw std::runtime_error("Evaluation stack index out of bounds");
        }
        return stack_[index];
    }

    void rotate_top(std::size_t count) {
        if (count < 2 || count > stack_.size())
            throw std::runtime_error("Invalid stack rotation");
        std::rotate(stack_.end() - count, stack_.end() - count + 1, stack_.end());
    }

    void swap_top() {
        if (stack_.size() < 2)
            throw std::runtime_error("Evaluation stack underflow");
        std::swap(stack_[stack_.size() - 1], stack_[stack_.size() - 2]);
    }

    const std::size_t CHUNK_SIZE = 16;

    void push_n(std::size_t n) {
        if (stack_.size() + n > stack_.capacity()) {
            stack_.reserve(stack_.size() + CHUNK_SIZE);
        }
        stack_.resize(stack_.size() + n);
    }

    void push(const SValue& value) {
        if (std::holds_alternative<TemporaryString>(value)) {
            throw std::runtime_error("Cannot push a TemporaryString directly");
        }
        SValue copy = value;
        if (stack_.size() + 1 > stack_.capacity()) {
            stack_.reserve(stack_.size() + CHUNK_SIZE);
        }
        stack_.push_back(std::move(copy));
    }

    void push_temp_string(std::string_view str) {
        constexpr auto max = std::numeric_limits<uint32_t>::max();
        if (str.size() > max || cat_buffer_.size() > max - str.size()) {
            throw std::length_error("Temporary string buffer exceeds its representable size");
        }
        TemporaryString tmp;
        tmp.offset = cat_buffer_.size();
        tmp.length = str.size();
        cat_buffer_.append(str);
        try {
            stack_.push_back(tmp);
        } catch (...) {
            cat_buffer_.resize(tmp.offset);
            throw;
        }
    }

    // The returned view is invalidated by mutations of the temporary string buffer.
    std::string_view fetch_temp_string(std::size_t sp) const {
        if (sp >= stack_.size()) {
            throw std::runtime_error("Evaluation stack index out of bounds");
        }
        const SValue& value = stack_[sp];
        if (!std::holds_alternative<TemporaryString>(value)) {
            throw std::runtime_error("Expected a temporary string at the given stack position");
        }
        TemporaryString tmp = std::get<TemporaryString>(value);
        if (tmp.length == 0)
            return {};
        return std::string_view(cat_buffer_.data() + tmp.offset, tmp.length);
    }

    // Views of temporaries are invalidated by mutations of the temporary string buffer.
    std::string_view string_at(std::size_t pos) const {
        const auto& value = (*this)[pos];
        if (std::holds_alternative<TemporaryString>(value))
            return fetch_temp_string(pos);
        if (const auto* string = std::get_if<LpcStringRef>(&value); string && *string)
            return (*string)->view();
        if (const auto* buffer = std::get_if<LpcBufferRef>(&value); buffer && *buffer)
            return (*buffer)->data;
        throw std::runtime_error("Expected a string operand");
    }

    std::string_view top_string() const {
        if (stack_.empty())
            throw std::runtime_error("Evaluation stack is empty");
        return string_at(stack_.size() - 1);
    }

    void concat_top_strings() {
        if (stack_.size() < 2)
            throw std::runtime_error("Evaluation stack underflow");
        const auto left = string_at(stack_.size() - 2);
        const auto right = string_at(stack_.size() - 1);
        if (std::holds_alternative<TemporaryString>(stack_[stack_.size() - 2]) &&
            std::holds_alternative<TemporaryString>(stack_.back())) {
            const auto& left_temp = std::get<TemporaryString>(stack_[stack_.size() - 2]);
            const auto& right_temp = std::get<TemporaryString>(stack_.back());
            if (static_cast<std::size_t>(right_temp.offset) + right_temp.length == cat_buffer_.size() &&
                static_cast<std::size_t>(left_temp.offset) + left_temp.length == right_temp.offset) {
                stack_.pop_back(); // Remove the right operand as it has been merged with the left
                auto& combined = std::get<TemporaryString>(stack_.back());
                combined.length = static_cast<uint32_t>(left.size() + right.size());
                return;
            }
        }
        constexpr auto max = std::numeric_limits<uint32_t>::max();
        if (left.size() > max || right.size() > max - left.size())
            throw std::length_error("Temporary string buffer exceeds its representable size");
        std::string combined;
        combined.reserve(left.size() + right.size());
        combined.append(left);
        combined.append(right);
        push_temp_string(combined);
        pop_i(stack_.size() - 3, 2);
    }

    void push_copy(std::size_t source) {
        const SValue& value = (*this)[source];
        if (std::holds_alternative<TemporaryString>(value)) {
            push_temp_string(fetch_temp_string(source));
        } else {
            push(value); // safe for immutable storage types like LpcStringRef and others
        }
    }

    void assign_copy(std::size_t destination, std::size_t source) {
        if (destination == source)
            return;
        push_copy(source);
        release(destination);
        stack_[destination] = std::move(stack_.back());
        stack_.pop_back();
    }

    void assign(std::size_t destination, const SValue& value) {
        if (std::holds_alternative<TemporaryString>(value))
            throw std::runtime_error("Cannot assign a TemporaryString directly");
        SValue copy = value;
        release(destination);
        stack_[destination] = std::move(copy);
    }

    /**
     * @brief Assign a string value to a local variable slot, handling temporaries efficiently.
     * 
     * For LpcStringRef and LpcBufferRef (shared values), stores the reference directly
     * without allocation (value semantics). For TemporaryString, only then creates an
     * LpcBuffer from the fabric pool when needed. Non-string values are stored as by
     * assign_copy().
     */
    void assign_value(std::size_t destination, ManagedRuntime& fabric) {
        if (destination >= stack_.size())
            throw std::runtime_error("Evaluation stack index out of bounds");
        const auto& top = stack_.back();
        
        if (std::holds_alternative<TemporaryString>(top)) {
            // For TemporaryString: extract bytes and create a buffer
            const auto source = top_string();
            auto* current = std::get_if<LpcBufferRef>(&stack_[destination]);
            if (current && *current) {
                if (current->use_count() == 1) { // the destination buffer is unshared
                    // Reuse the existing buffer in place; no release needed since we're
                    // modifying the buffer's contents, not replacing the reference.
                    (*current)->data.assign(source);
                    return;
                }
            }
            auto buffer = fabric.make_buffer(source.size());
            buffer->data.assign(source);
            release(destination); // may compact temporaries, so copy the source first
            stack_[destination] = std::move(buffer);
        }
        else {
            // For non-temporary types, do assign_copy (value semantics)
            assign_copy(destination, stack_.size() - 1);
        }
        
    }

    /**
     * @brief Move `bytes` into an LpcBuffer held by the destination slot, swapping
     * storage with an unshared buffer or else a new one from the fabric. Clears `bytes`.
     */
    void swap_into_buffer(std::size_t destination, std::string& bytes, ManagedRuntime& fabric) {
        if (destination >= stack_.size())
            throw std::runtime_error("Evaluation stack index out of bounds");
        auto* current = std::get_if<LpcBufferRef>(&stack_[destination]);
        if (current && *current && current->use_count() == 1) {
            (*current)->data.swap(bytes);
        } else {
            auto buffer = fabric.make_buffer();
            buffer->data.swap(bytes);
            release(destination);
            stack_[destination] = std::move(buffer);
        }
        bytes.clear();
    }

    void pop_n(std::size_t n) {
        if (n > stack_.size())
            throw std::runtime_error("Evaluation stack underflow");
        while (n--)
            pop();
    }

    void pop_i(std::size_t pos, std::size_t n) {
        if (pos > stack_.size() || n > stack_.size() - pos) {
            throw std::runtime_error("Evaluation stack underflow");
        }
        for (std::size_t i = pos; i < pos + n; ++i)
            release(i);
        stack_.erase(stack_.begin() + pos, stack_.begin() + pos + n);
    }

    SValue pop() {
        if (stack_.empty())
            throw std::runtime_error("Evaluation stack underflow");
        SValue value = stack_.back();
        if (std::holds_alternative<TemporaryString>(value)) {
            value = std::monostate{};
        }
        release(stack_.size() - 1);
        stack_.pop_back();
        return value;
    }

    const SValue& top() const {
        if (stack_.empty()) {
            throw std::runtime_error("Evaluation stack is empty");
        }
        return stack_.back();
    }

    bool empty() const { return stack_.empty(); }

    std::size_t size() const { return stack_.size(); }

private:
    void release(std::size_t pos) {
        auto* tmp = std::get_if<TemporaryString>(&stack_[pos]);
        if (!tmp)
            return;
        const std::size_t offset = tmp->offset;
        const std::size_t length = tmp->length;
        stack_[pos] = std::monostate{};
        if (length == 0)
            return;
        if (offset + length == cat_buffer_.size()) {
            cat_buffer_.resize(offset);
            return;
        }
        cat_buffer_.erase(offset, length);
        for (auto& value : stack_) {
            if (auto* other = std::get_if<TemporaryString>(&value)) {
                if (other->length != 0 && other->offset >= offset + length)
                    other->offset -= length;
            }
        }
    }

    std::vector<SValue> stack_;
    std::string cat_buffer_; // buffer for all pushed strings, optimized for string concatenation
};

class ReturnStack {
public:
    struct Frame {
        const uint8_t* pc;          // program counter (address of next instruction)
        std::size_t fp;             // frame pointer for the current frame (position of first argument in data stack)
        std::size_t vbp;            // variable base pointer (position of global variable #0 in self_)
        std::size_t mbp;            // mount base pointer (position of first local mount in the execution-owned mount stack)
        std::size_t ubp;            // base of this function's lexical using contexts
        const uint8_t* start;       // start of the bytecode segment
        const uint8_t* end;         // end of the bytecode segment
        lpcvm::ObjectRef obj;       // retain the caller while another object executes
        const ObjectClass* prog;
        ObjectState* self;
        std::shared_ptr<ManagedRuntime> fabric;
        std::size_t call_slots;     // operands before the first argument (1 local, 2 remote)
    };

    void push(const uint8_t* pc, std::size_t fp, std::size_t vbp, std::size_t mbp,
              const uint8_t* start, const uint8_t* end, lpcvm::ObjectRef obj,
              std::size_t ubp = 0, const ObjectClass* prog = nullptr,
              ObjectState* self = nullptr, std::shared_ptr<ManagedRuntime> fabric = {},
              std::size_t call_slots = 1) {
        stack_.push_back({pc, fp, vbp, mbp, ubp, start, end, obj, prog, self,
                          std::move(fabric), call_slots});
    }

    void pop() {
        if (stack_.empty()) {
            throw std::runtime_error("Return stack underflow");
        }
        stack_.pop_back();
    }

    Frame& top() {
        if (stack_.empty()) {
            throw std::runtime_error("Return stack is empty");
        }
        return stack_.back();
    }

    bool empty() const { return stack_.empty(); }

    std::size_t size() const { return stack_.size(); }

private:
    std::vector<Frame> stack_;
};

/**
 * @brief Represents a RAII execution context for a function or method in the
 * virtual machine.
 *
 * This structure holds the bytecode segment, the associated object class,
 * and the current object state. It is used to track the execution of a
 * function or method, including its start and end positions in the bytecode.
 *
 * When constructed with a lpcvm::ObjectRef, the Execution struct holds a strong
 * reference to the object to ensure it remains alive during execution (RAII).
 */
struct Execution {
    using FabricType = ManagedRuntime;

    Execution() = default;

    Execution(std::shared_ptr<FabricType> sb)
        : Execution() {
        fabric_ = std::move(sb);
    }

    Execution(const uint8_t* bytecode, std::size_t size, const ObjectClass* prog = nullptr)
        : start_(bytecode), end_(bytecode + size), prog_(prog), self_(nullptr), var0_(0), fabric_(nullptr) {
    }

    Execution(const uint8_t* bytecode, std::size_t size, std::size_t offset, lpcvm::ObjectRef obj)
        : start_(bytecode), end_(bytecode + size), var0_(offset), obj_ref_(obj) {
        if (obj_ref_) {
            auto* lpc_object = dynamic_cast<LpcObject*>(&*obj_ref_);
            if (!lpc_object)
                throw std::invalid_argument("Execution requires an LPC object");
            prog_ = lpc_object->program().get();
            self_ = lpc_object->state();
            fabric_ = obj_ref_->retain_fabric();
        }
        else {
            prog_ = nullptr;
            self_ = nullptr;
            fabric_ = nullptr;
        }
    }

    std::size_t length() const { return (start_ && end_) ? (end_ - start_) : 0; }

    /**
     * @brief Sets the execution context for the current execution.
     *
     * @param sb The fabric (sandbox) associated with the execution context.
     * @param bytecode The pointer to the start of the bytecode segment.
     * @param size The size of the bytecode segment.
     * @param prog The object class associated with the bytecode.
     * @return A reference to the current Execution object for chaining.
     */
    Execution& with_execution_context(std::shared_ptr<FabricType> sb, const uint8_t* bytecode, std::size_t size, const ObjectClass* prog = nullptr) {
        fabric_ = std::move(sb);
        start_ = bytecode;
        end_ = bytecode + size;
        prog_ = prog;
        num_mounts_ = 0;
        return *this;
    }

    /**
     * @brief Sets the object state for the execution context.
     *
     * @param self The object state to associate with the execution.
     * @param vbp The variable base pointer within the object state.
     * @param mbp The mount base pointer within the object state.
     * @return A reference to the current Execution object for chaining.
     */
    Execution& with_object_state(ObjectState* self, std::size_t vbp = 0, std::size_t mbp = 0);

    /**
     * @brief Executes the bytecode within the current execution context.
     *
     * @param control The return stack for managing function calls.
     * @param stack The data stack for managing operands and local variables.
     * @param num_args The number of arguments passed to the function.
     * @param has_keywords Indicates if the function call includes keyword arguments.
     * @return An integer status code indicating the result of execution.
     */
    int execute(ReturnStack& control, DataStack& stack, std::size_t num_args = 0,
                bool has_keywords = false);

private:
    int execute_impl(ReturnStack& control, DataStack& stack, std::size_t num_args,
                     bool has_keywords);

public:

    const uint8_t* start_ = nullptr;
    const uint8_t* end_ = nullptr;
    const ObjectClass* prog_ = nullptr; // bytecode site to get F_CALL entry
    ObjectState* self_ = nullptr;
    std::size_t var0_ = 0; // position of global variable #0 in self_ (inheritance offset)
    std::size_t mnt0_ = 0; // mount base pointer (position of first local mount in the execution-owned mount stack)
    uint32_t num_mounts_ = 0; // local mount slots for the host-entered method
    std::shared_ptr<FabricType> fabric_; // fabric associated with the execution context
    lpcvm::ObjectRef obj_ref_;  // holds a strong reference when constructed with lpcvm::ObjectRef
};

} // namespace lpcvm
