// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "config.hpp"
#include "code_generator.hpp"
#include "const_pool.hpp"
#include "lpc_compiler.hpp"
#include "native_module.hpp"
#include "object_class.hpp"
#include "object_state.hpp"
#include "vm_executor.hpp"
#include "vm_exception.hpp"
#include "vm_opcodes.hpp"
#include "vm_sandbox.hpp"
#include <cstdint>
#include <limits>
#include <thread>
#include <gtest/gtest.h>

namespace {
void append_noop_instructions(std::vector<uint8_t>& bytecode, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        bytecode.push_back(F_PUSH_N);
        bytecode.push_back(0);
    }
}
}

TEST(VMExecutorTest, MaintenanceRequestIsServicedDuringExecution) {
    struct Runtime : ManagedRuntime {
        std::atomic<bool> ready{false};
        std::atomic<bool> signaled{false};
        lpcvm::DataStack* stack = nullptr;
        std::size_t second_stack_size = 0;
        int calls = 0;
        void maintain(MaintenanceClock::time_point) override {
            ++calls;
            collect_garbage();
            if (calls == 1) {
                ready.store(true, std::memory_order_release);
                while (!signaled.load(std::memory_order_acquire))
                    std::this_thread::yield();
            } else
                second_stack_size = stack->size();
        }
    };
    auto fabric = std::make_shared<Runtime>();
    auto live = fabric->make_container<LpcArrayRef>(1);
    (*live)[0].value = int32_t{42};
    lpcvm::Handle<LpcArray, LpcArrayRef> live_handle(live);
    auto garbage = fabric->make_container<LpcArrayRef>(1);
    (*garbage)[0].value = garbage;
    lpcvm::Handle<LpcArray, LpcArrayRef> garbage_handle(garbage);
    garbage.reset();
    lpcvm::DataStack stack;
    stack.push(live);
    live.reset();
    fabric->stack = &stack;
    lpcvm::ReturnStack control;
    std::vector<uint8_t> bytecode;
    append_noop_instructions(bytecode, 1023);
    bytecode.insert(bytecode.end(), {F_PUSH_N, 1, F_POP_N, 1, F_RETURN, 1});
    lpcvm::Execution code(fabric);
    code.with_execution_context(fabric, bytecode.data(), bytecode.size());
    fabric->request_maintenance();
    std::jthread timer([&](std::stop_token stop) {
        while (!fabric->ready.load(std::memory_order_acquire)) {
            if (stop.stop_requested())
                return;
            std::this_thread::yield();
        }
        fabric->request_maintenance();
        fabric->signaled.store(true, std::memory_order_release);
    });
    const int result = code.execute(control, stack, 1);
    timer.join();
    EXPECT_EQ(result, 1);
    EXPECT_EQ(fabric->calls, 2);
    EXPECT_EQ(fabric->second_stack_size, 2u);
    EXPECT_FALSE(fabric->maintenance_requested());
    EXPECT_TRUE(garbage_handle.expired());
    ASSERT_FALSE(live_handle.expired());
    EXPECT_EQ(std::get<int32_t>((*std::get<LpcArrayRef>(stack.top()))[0].value), 42);
}

TEST(VMExecutorTest, MaintenanceFailureEscapesLpcCatchAndRemainsPending) {
    struct Runtime : ManagedRuntime {
        int calls = 0;
        void maintain(MaintenanceClock::time_point) override {
            if (++calls == 1)
                request_maintenance();
            else if (calls == 2)
                throw std::logic_error("maintenance failure");
        }
    };
    auto fabric = std::make_shared<Runtime>();
    std::vector<uint8_t> bytecode;
    append_noop_instructions(bytecode, 1023);
    bytecode.insert(bytecode.end(), {
        F_CATCH_BEGIN, 2, F_PUSH_N, 0, F_CATCH_END, 0, F_RETURN, 0
    });
    lpcvm::Execution code(fabric);
    code.with_execution_context(fabric, bytecode.data(), bytecode.size());
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    fabric->request_maintenance();
    EXPECT_THROW(code.execute(control, stack), std::logic_error);
    EXPECT_TRUE(fabric->maintenance_requested());
    fabric->service_maintenance_request();
    EXPECT_FALSE(fabric->maintenance_requested());
    EXPECT_EQ(fabric->calls, 3);
}

TEST(VMExecutorTest, MaintenanceWaitsForExtendedInstruction) {
    struct Runtime : ManagedRuntime {
        lpcvm::DataStack* stack = nullptr;
        std::size_t observed = 0;
        int calls = 0;
        void maintain(MaintenanceClock::time_point) override {
            if (++calls == 1)
                request_maintenance();
            else
                observed = stack->size();
        }
    };
    auto fabric = std::make_shared<Runtime>();
    std::vector<uint8_t> bytecode;
    append_noop_instructions(bytecode, 1023);
    bytecode.insert(bytecode.end(), {
        F_EXTENDED_ARG, 1, F_PUSH_N, 0,
        F_EXTENDED_ARG, 1, F_POP_N, 0, F_RETURN, 0
    });
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    fabric->stack = &stack;
    lpcvm::Execution code(fabric);
    code.with_execution_context(fabric, bytecode.data(), bytecode.size());
    fabric->request_maintenance();
    EXPECT_EQ(code.execute(control, stack), 0);
    EXPECT_EQ(fabric->calls, 2);
    EXPECT_EQ(fabric->observed, 256u);
    EXPECT_TRUE(stack.empty());
}

TEST(VMExecutorTest, MaintenanceIsDeferredDuringNestedExecution) {
    struct Runtime : ManagedRuntime {
        int calls = 0;
        int calls_after_nested = 0;
        void maintain(MaintenanceClock::time_point) override {
            if (++calls != 1)
                return;
            request_maintenance();
            const uint8_t bytecode[] = {F_RETURN, 0};
            lpcvm::Execution nested(shared_from_this());
            nested.with_execution_context(shared_from_this(), bytecode, sizeof(bytecode));
            lpcvm::DataStack stack;
            lpcvm::ReturnStack control;
            nested.execute(control, stack);
            calls_after_nested = calls;
        }
    };
    auto fabric = std::make_shared<Runtime>();
    std::vector<uint8_t> bytecode;
    append_noop_instructions(bytecode, 1024);
    bytecode.insert(bytecode.end(), {F_RETURN, 0});
    lpcvm::Execution code(fabric);
    code.with_execution_context(fabric, bytecode.data(), bytecode.size());
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    fabric->request_maintenance();
    EXPECT_EQ(code.execute(control, stack), 0);
    EXPECT_EQ(fabric->calls_after_nested, 1);
    EXPECT_EQ(fabric->calls, 2);
}

TEST(VMExecutorTest, MaintenanceChecksEntryAndInstructionWindow) {
    struct Runtime : ManagedRuntime {
        int calls = 0;
        void maintain(MaintenanceClock::time_point) override {
            if (++calls == 1)
                request_maintenance();
        }
    };
    auto fabric = std::make_shared<Runtime>();
    std::vector<uint8_t> bytecode;
    append_noop_instructions(bytecode, 1022);
    bytecode.insert(bytecode.end(), {F_RETURN, 0});
    lpcvm::Execution code(fabric);
    code.with_execution_context(fabric, bytecode.data(), bytecode.size());
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    fabric->request_maintenance();
    EXPECT_EQ(code.execute(control, stack), 0);
    EXPECT_EQ(fabric->calls, 1);
    EXPECT_TRUE(fabric->maintenance_requested());

    lpcvm::Execution empty(fabric);
    EXPECT_EQ(empty.execute(control, stack), 0);
    EXPECT_EQ(fabric->calls, 2);
    EXPECT_FALSE(fabric->maintenance_requested());

    fabric->calls = 0;
    bytecode.insert(bytecode.end() - 2, {F_PUSH_N, 0});
    code.with_execution_context(fabric, bytecode.data(), bytecode.size());
    fabric->request_maintenance();
    EXPECT_EQ(code.execute(control, stack), 0);
    EXPECT_EQ(fabric->calls, 2);
    EXPECT_FALSE(fabric->maintenance_requested());
}

TEST(VMExecutorTest, MaintenanceWindowRepeats) {
    struct Runtime : ManagedRuntime {
        lpcvm::DataStack* stack = nullptr;
        std::size_t last_stack_size = 0;
        int calls = 0;
        void maintain(MaintenanceClock::time_point) override {
            ++calls;
            last_stack_size = stack->size();
            if (calls < 3)
                request_maintenance();
        }
    };
    auto fabric = std::make_shared<Runtime>();
    std::vector<uint8_t> bytecode;
    append_noop_instructions(bytecode, 2047);
    bytecode.insert(bytecode.end(), {F_PUSH_N, 1, F_POP_N, 1, F_RETURN, 0});
    lpcvm::Execution code(fabric);
    code.with_execution_context(fabric, bytecode.data(), bytecode.size());
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    fabric->stack = &stack;
    fabric->request_maintenance();
    EXPECT_EQ(code.execute(control, stack), 0);
    EXPECT_EQ(fabric->calls, 3);
    EXPECT_EQ(fabric->last_stack_size, 1u);
    EXPECT_FALSE(fabric->maintenance_requested());
}

TEST(VMExecutorTest, DefaultExecutionIsEmpty) {
    lpcvm::Execution code;
    EXPECT_EQ(code.length(), 0u);
    EXPECT_EQ(code.prog_, nullptr);
    EXPECT_FALSE(code.obj_ref_);
    EXPECT_EQ(code.var0_, 0u);
    EXPECT_FALSE(code.fabric_);
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    EXPECT_EQ(code.execute(control, stack), 0);
}

TEST(VMExecutorTest, ClonePackageRejectsMalformedBytecode) {
    auto fabric = std::make_shared<ManagedRuntime>();
    for (const std::vector<uint8_t>& bytecode : {
            std::vector<uint8_t>{F_CLONE_PACKAGE},
            std::vector<uint8_t>{F_CLONE_PACKAGE, 0},
            std::vector<uint8_t>{F_PUSH_N, 2, F_CLONE_PACKAGE, 1}}) {
        lpcvm::Execution code(fabric);
        code.with_execution_context(fabric, bytecode.data(), bytecode.size());
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        EXPECT_THROW(code.execute(control, stack), std::runtime_error);
    }
}

TEST(VMExecutorTest, DestructValidatesOperandsAndClearsExpiredHandles) {
    for (const std::vector<uint8_t>& bytecode : {
            std::vector<uint8_t>{F_DESTRUCT},
            std::vector<uint8_t>{F_DESTRUCT, 0},
            std::vector<uint8_t>{F_PUSH_N, 1, F_DESTRUCT, 1},
            std::vector<uint8_t>{F_PUSH_N, 1, F_DESTRUCT, 0}}) {
        lpcvm::Execution code(bytecode.data(), bytecode.size());
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        EXPECT_THROW(code.execute(control, stack), std::runtime_error);
    }
    auto runtime = std::make_shared<ManagedRuntime>();
    lpcvm::ObjectHandle expired;
    {
        auto object = lpcvm::create_shared<LpcObject>(runtime, nullptr);
        expired = lpcvm::ObjectHandle(object);
    }
    const uint8_t bytecode[] = {F_DESTRUCT, 0, F_RETURN, 1};
    lpcvm::Execution code(bytecode, sizeof(bytecode));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(expired);
    ASSERT_EQ(code.execute(control, stack, 1), 1);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(stack.top()));
}

TEST(VMExecutorTest, ContainmentRejectsMalformedBytecode) {
    for (const auto opcode : {F_ENVIRONMENT, F_CONTAINS, F_MOVE_OBJECT}) {
        const uint8_t count = opcode == F_ENVIRONMENT ? 1 : 2;
        for (const std::vector<uint8_t>& bytecode : {
            std::vector<uint8_t>{static_cast<uint8_t>(opcode)},
            std::vector<uint8_t>{static_cast<uint8_t>(opcode), 0},
            std::vector<uint8_t>{F_PUSH_N, static_cast<uint8_t>(count - 1), static_cast<uint8_t>(opcode), 0},
            std::vector<uint8_t>{F_PUSH_N, count, static_cast<uint8_t>(opcode), 1},
            std::vector<uint8_t>{F_PUSH_N, count, static_cast<uint8_t>(opcode), 0},
            std::vector<uint8_t>{F_PUSH_N, count, F_EXTENDED_ARG, 1, static_cast<uint8_t>(opcode), 0}
        }) {
            SCOPED_TRACE(opcode);
            lpcvm::Execution code(bytecode.data(), bytecode.size());
            lpcvm::ReturnStack control;
            lpcvm::DataStack stack;
            stack.push(int32_t{123});
            EXPECT_THROW(code.execute(control, stack), std::runtime_error);
            EXPECT_EQ(std::get<int32_t>(stack[0]), 123);
        }
    }
}

TEST(VMExecutorTest, IterationRejectsMalformedBytecode) {
    auto fabric = std::make_shared<ManagedRuntime>();
    for (const std::vector<uint8_t>& bytecode : {
            std::vector<uint8_t>{F_ITER_INIT},
            std::vector<uint8_t>{F_ITER_INIT_SINGLE},
            std::vector<uint8_t>{F_ITER_NEXT},
            std::vector<uint8_t>{F_PUSH_N, 5, F_ITER_INIT, 0},
            std::vector<uint8_t>{F_PUSH_N, 5, F_ITER_INIT_SINGLE, 0},
            std::vector<uint8_t>{F_PUSH_N, 6, F_ITER_NEXT, 1},
            std::vector<uint8_t>{F_PUSH_N, 6, F_ITER_INIT, 0},
            std::vector<uint8_t>{F_PUSH_N, 6, F_ITER_NEXT, 0}}) {
        lpcvm::Execution code(fabric);
        code.with_execution_context(fabric, bytecode.data(), bytecode.size());
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        EXPECT_THROW(code.execute(control, stack), std::runtime_error);
    }
}

TEST(VMExecutorTest, ScalarMatchHandlesObjectsAndZero) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto first = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    auto second = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    lpcvm::ObjectHandle expired;
    {
        auto temporary = lpcvm::create_shared<LpcObject>(runtime, nullptr);
        expired = lpcvm::ObjectHandle(temporary);
    }
    const lpcvm::ObjectHandle first_handle(first);
    const lpcvm::ObjectHandle second_handle(second);
    const uint8_t bytecode[] = {F_MATCH_SCALAR, 0, F_RETURN, 1};
    struct TestCase { SValue lhs; SValue rhs; int32_t expected; };
    for (const auto& test : std::vector<TestCase>{
        {first_handle, first_handle, 1},
        {first_handle, second_handle, 0},
        {first_handle, int32_t{0}, 0},
        {expired, int32_t{0}, 1},
        {double{0}, expired, 1},
        {expired, std::monostate{}, 1},
        {expired, lpcvm::ObjectHandle{}, 1},
        {first_handle, expired, 0}
    }) {
        lpcvm::Execution code(bytecode, sizeof(bytecode));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(test.lhs);
        stack.push(test.rhs);
        ASSERT_EQ(code.execute(control, stack, 2), 1);
        ASSERT_EQ(stack.size(), 1u);
        EXPECT_EQ(std::get<int32_t>(stack.top()), test.expected);
    }
}

TEST(VMExecutorTest, ExecutionAndCopyRetainFabric) {
    auto fabric = std::make_shared<ManagedRuntime>();
    std::weak_ptr<ManagedRuntime> lifetime = fabric;
    {
        lpcvm::Execution code(fabric);
        lpcvm::Execution copy = code;
        fabric.reset();
        EXPECT_FALSE(lifetime.expired());
        code = lpcvm::Execution{};
        EXPECT_FALSE(lifetime.expired());
        EXPECT_EQ(copy.fabric_, lifetime.lock());
    }
    EXPECT_TRUE(lifetime.expired());
}

TEST(VMExecutorTest, BindingReplacesAndRetainsFabric) {
    auto fabric = std::make_shared<ManagedRuntime>();
    std::weak_ptr<ManagedRuntime> old_lifetime = fabric;
    lpcvm::Execution code(fabric);
    fabric.reset();
    auto replacement = std::make_shared<ManagedRuntime>();
    std::weak_ptr<ManagedRuntime> lifetime = replacement;
    const uint8_t bytecode[] = {F_RETURN, 0};
    EXPECT_EQ(&code.with_execution_context(replacement, bytecode, sizeof(bytecode)), &code);
    replacement.reset();
    EXPECT_TRUE(old_lifetime.expired());
    EXPECT_FALSE(lifetime.expired());
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    EXPECT_EQ(code.execute(control, stack), 0);
    code.with_execution_context(nullptr, bytecode, sizeof(bytecode));
    EXPECT_TRUE(lifetime.expired());
}

TEST(VMExecutorTest, ObjectBindingPreservesExecutionFabric) {
    auto fabric = std::make_shared<ManagedRuntime>();
    std::weak_ptr<ManagedRuntime> lifetime = fabric;
    auto object = lpcvm::create_shared<LpcObject>(fabric, std::make_shared<ObjectClass>(1));
    lpcvm::ObjectHandle object_lifetime(object);
    {
        lpcvm::Execution code(fabric);
        EXPECT_EQ(&code.with_object(object, 1), &code);
        EXPECT_EQ(code.fabric_, fabric);
        EXPECT_EQ(code.obj_ref_, lpcvm::ObjectRef(object));
        EXPECT_EQ(code.var0_, 1u);
        object.reset();
        EXPECT_FALSE(object_lifetime.expired());
        fabric.reset();
        EXPECT_FALSE(lifetime.expired());
        code.with_object({});
        EXPECT_TRUE(object_lifetime.expired());
        EXPECT_EQ(code.fabric_, lifetime.lock());
    }
    EXPECT_TRUE(lifetime.expired());
}

TEST(VMExecutorTest, ExpiredObjectFabricDoesNotRetainFabric) {
    auto fabric = std::make_shared<ManagedRuntime>();
    auto object = lpcvm::create_shared<LpcObject>(fabric, std::make_shared<ObjectClass>(1));
    ASSERT_EQ(object->retain_fabric(), fabric);
    fabric.reset();
    EXPECT_FALSE(object->retain_fabric());
    const uint8_t bytecode[] = {F_RETURN, 0};
    lpcvm::Execution code(bytecode, sizeof(bytecode), 0, object);
    EXPECT_FALSE(code.fabric_);
    EXPECT_EQ(code.obj_ref_, lpcvm::ObjectRef(object));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    EXPECT_EQ(code.execute(control, stack), 0);
}

TEST(VMExecutorTest, ObjectExecutionRetainsFabricWithoutOwnershipCycle) {
    auto fabric = std::make_shared<ManagedRuntime>();
    std::weak_ptr<ManagedRuntime> lifetime = fabric;
    auto handle = LpcObject::create(fabric, "test/execution", std::make_shared<ObjectClass>(1));
    ASSERT_TRUE(handle.lock().has_value());
    const uint8_t bytecode[] = {F_STORE_GLOBAL, 0, F_RETURN, 1};
    {
        lpcvm::Execution code(bytecode, sizeof(bytecode), 0, *handle.lock()); // keep fabric alive during execution (RAII)
        ASSERT_EQ(code.fabric_, fabric);
        ASSERT_EQ(code.obj_ref_->retain_fabric(), fabric);
        fabric.reset();
        EXPECT_FALSE(lifetime.expired());
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push_temp_string("retained");
        ASSERT_EQ(code.execute(control, stack, 1), 1);
        auto* object = dynamic_cast<LpcObject*>(&*code.obj_ref_);
        ASSERT_NE(object, nullptr);
        ASSERT_TRUE(std::holds_alternative<LpcStringRef>(object->variable_at(0).value));
        EXPECT_EQ(std::get<LpcStringRef>(object->variable_at(0).value)->view(), "retained");
    }
    EXPECT_TRUE(lifetime.expired());
    EXPECT_TRUE(handle.expired());
}

TEST(VMExecutorTest, ObjectWithoutStateCanRetainFabric) {
    auto fabric = std::make_shared<ManagedRuntime>();
    std::weak_ptr<ManagedRuntime> lifetime = fabric;
    auto object = lpcvm::create_shared<LpcObject>(fabric, nullptr);
    ASSERT_EQ(object->program(), nullptr);
    EXPECT_THROW(object->variable_at(0), std::runtime_error);
    EXPECT_THROW(object->status_index(0), std::runtime_error);
    const uint8_t bytecode[] = {F_RETURN, 0};
    {
        lpcvm::Execution code(bytecode, sizeof(bytecode), 0, object);
        ASSERT_EQ(code.fabric_, fabric);
        EXPECT_EQ(code.obj_ref_, lpcvm::ObjectRef(object));
        fabric.reset();
        EXPECT_FALSE(lifetime.expired());
    }
    EXPECT_TRUE(lifetime.expired());
    EXPECT_FALSE(object->retain_fabric());
}

TEST(VMExecutorTest, EmptyFunction) {
    ManagedRuntime fabric;
    ConstTable consts(fabric);
    ObjectClass prog(0, &consts);
    std::vector<uint8_t> bytecode = {};
    lpcvm::Execution code(bytecode.data(), bytecode.size(), &prog); // zero-length bytecode
    EXPECT_EQ(code.length(), 0);
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    EXPECT_EQ(code.execute(control, stack), 0);
    EXPECT_EQ(stack.size(), 0);
}

TEST(VMExecutorTest, BasicExecution) {
    ManagedRuntime fabric;
    ConstTable consts(fabric);
    auto c1 = consts.find_or_add(int32_t{123});
    auto c2 = consts.find_or_add(int32_t{456});
    ObjectClass prog(0, &consts); 

    std::vector<uint8_t> bytecode;
    lpcvm::Bytecode bgen(bytecode);
    bgen.emit(F_CONST_I4, c1)
        .emit(F_CONST_I4, c2)
        .emit(F_BINARY_OP, oparg::ADD)
        .emit(F_RETURN, 1);

    // Example test for basic execution
    lpcvm::Execution code(bytecode.data(), bytecode.size(), &prog);
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    EXPECT_NO_THROW(code.execute(control, stack));
    EXPECT_EQ(stack.size(), 1);

    auto res = stack.pop();
    ASSERT_TRUE(std::holds_alternative<int32_t>(res));
    EXPECT_EQ(std::get<int32_t>(res), 123 + 456);
}

TEST(VMExecutorTest, DivisionByZeroIncludesExpressionSourceLocation) {
    LpcCompiler compiler;
    compiler.set_filename("division.lpc");
    ASSERT_TRUE(compiler.parse("int divide() {\n    return 12 / 0;\n}"));
    auto object = compiler.generate_code();
    ASSERT_NE(object, nullptr);
    lpcvm::Execution code;
    ASSERT_TRUE(object->lookup_method("divide", &code));

    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    try {
        code.execute(control, stack);
        FAIL() << "Expected division by zero to throw";
    }
    catch (const lpcvm::Exception<std::runtime_error>& error) {
        EXPECT_EQ(error.source_file(), "division.lpc");
        EXPECT_EQ(error.func_name(), "divide");
        EXPECT_EQ(error.lineno(), 2);
        EXPECT_EQ(error.column(), 12);
        EXPECT_STREQ(error.what(), "division.lpc:2:12: In function `divide()': Division by zero");
    }
}

TEST(VMExecutorTest, StackHelperErrorIncludesSourceLocation) {
    LpcCompiler compiler;
    compiler.set_filename("argument.lpc");
    ASSERT_TRUE(compiler.parse("int read(int value) {\n    return value;\n}"));
    auto object = compiler.generate_code();
    ASSERT_NE(object, nullptr);
    lpcvm::Execution entry;
    ASSERT_TRUE(object->lookup_method("read", &entry));
    // Skip the function prologue to exercise an invalid local access.
    lpcvm::Execution code(entry.start_ + 2, entry.length() - 2, object.get());
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    try {
        code.execute(control, stack);
        FAIL() << "Expected invalid local access to throw";
    } catch (const lpcvm::Exception<std::runtime_error>& error) {
        EXPECT_FALSE(error.party());
        EXPECT_EQ(error.source_file(), "argument.lpc");
        EXPECT_EQ(error.func_name(), "read");
        EXPECT_EQ(error.lineno(), 2);
        EXPECT_STREQ(error.what(), "argument.lpc:2:12: In function `read()': Evaluation stack index out of bounds");
    }
}

TEST(VMExecutorTest, ExceptionRetainsRaisingObjectAfterUnwinding) {
    auto fabric = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    compiler.set_filename("party.lpc");
    ASSERT_TRUE(compiler.parse("int divide() {\n    return 12 / 0;\n}\nint call() { return divide(); }"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);

    for (const auto* method : {"divide", "call"}) {
        SCOPED_TRACE(method);
        LpcObject::HandleType handle;
        try {
            auto party = lpcvm::create_shared<LpcObject>(fabric, program);
            handle = LpcObject::HandleType(party);
            lpcvm::Execution entry;
            ASSERT_TRUE(program->lookup_method(method, &entry));
            lpcvm::Execution code(entry.start_, entry.length(), 0, party);
            lpcvm::ReturnStack control;
            lpcvm::DataStack stack;
            code.execute(control, stack);
            FAIL() << "Expected division by zero to throw";
        } catch (const lpcvm::Exception<std::runtime_error>& error) {
            ASSERT_FALSE(handle.expired());
            EXPECT_EQ(error.party(), *handle.lock());
            auto* party = dynamic_cast<LpcObject*>(&*error.party());
            ASSERT_NE(party, nullptr);
            EXPECT_EQ(party->program(), program);
            EXPECT_EQ(error.func_name(), "divide");
            EXPECT_STREQ(error.what(), "party.lpc:2:12: In function `divide()': Division by zero");
        }
        EXPECT_TRUE(handle.expired());
    }
}

TEST(VMExecutorTest, GlobalAccessErrorPreservesTypeAndSourceLocation) {
    LpcCompiler compiler;
    compiler.set_filename("global.lpc");
    ASSERT_TRUE(compiler.parse("int value;\nint read() {\n    return value;\n}"));
    auto object = compiler.generate_code();
    ASSERT_NE(object, nullptr);
    lpcvm::Execution code;
    ASSERT_TRUE(object->lookup_method("read", &code));
    auto receiver = lpcvm::create_shared<LpcObject>(nullptr, std::make_shared<ObjectClass>());
    code.with_object(receiver);
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    try {
        code.execute(control, stack);
        FAIL() << "Expected invalid global index to throw";
    } catch (const lpcvm::Exception<std::out_of_range>& error) {
        EXPECT_EQ(error.source_file(), "global.lpc");
        EXPECT_EQ(error.func_name(), "read");
        EXPECT_EQ(error.lineno(), 3);
        EXPECT_STREQ(error.what(), "global.lpc:3:12: In function `read()': Variable index out of range");
    }
}

TEST(VMExecutorTest, ErrorsWithoutSourceLocationsAreWrapped) {
    const std::vector<std::vector<uint8_t>> cases = {
        {F_RETURN, 1},
        {F_POP_N, 1},
        {F_SWAP, 0},
        {F_SWAP},
        {F_SWAP, 1},
        {F_COPY},
        {F_COPY, 0},
        {F_MATCH_SCALAR},
        {F_MATCH_SCALAR, 2},
        {F_MATCH_SCALAR, 0},
        {F_MATCH_SCALAR, 1},
        {F_PUSH_N, 1, F_MATCH_SCALAR, 0},
        {F_ROTATE},
        {F_ROTATE, 0},
        {F_ROTATE, 2},
        {F_LOAD_INDEX},
        {F_LOAD_INDEX, 2},
        {F_LOAD_INDEX, 0},
        {F_STORE_INDEX},
        {F_STORE_INDEX, 1},
        {F_STORE_INDEX, 0},
        {F_AGGREGATE_ARRAY},
        {F_AGGREGATE_ARRAY, 1},
        {F_AGGREGATE_ARRAY, 0},
        {F_ARRAY_APPEND},
        {F_ARRAY_APPEND, 1},
        {F_ARRAY_APPEND, 0},
        {F_PUSH_N, 2, F_ARRAY_APPEND, 0},
        {F_PUSH_N, 2, F_EXTENDED_ARG, 1, F_ARRAY_APPEND, 0},
        {F_AGGREGATE_MAPPING},
        {F_AGGREGATE_MAPPING, 1},
        {F_AGGREGATE_MAPPING, 0},
        {F_PUSH_N, 1, F_SWAP, 0},
        {F_STR_BEGIN},
        {F_JUMP, 2},
        {255, 0},
    };
    for (const auto& bytecode : cases) {
        SCOPED_TRACE(static_cast<int>(bytecode.front()));
        lpcvm::Execution code(bytecode.data(), bytecode.size());
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        try {
            code.execute(control, stack);
            FAIL() << "Expected invalid bytecode to throw";
        } catch (const lpcvm::Exception<std::runtime_error>& error) {
            EXPECT_EQ(error.source_file(), "<unknown-file>");
            EXPECT_EQ(error.lineno(), 0);
        }
    }
}

TEST(VMExecutorTest, ConstantPoolErrorsPreserveTheirTypes) {
    ManagedRuntime fabric;
    ConstTable consts(fabric);
    auto index = consts.find_or_add(int32_t{42});
    ObjectClass prog(0, &consts);
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    const uint8_t wrong_type[] = {F_CONST_STR, static_cast<uint8_t>(index)};
    lpcvm::Execution string_code(wrong_type, sizeof(wrong_type), &prog);
    EXPECT_THROW(string_code.execute(control, stack), lpcvm::Exception<std::invalid_argument>);
    const uint8_t invalid_index[] = {F_CONST_I4, 255};
    lpcvm::Execution numeric_code(invalid_index, sizeof(invalid_index), &prog);
    EXPECT_THROW(numeric_code.execute(control, stack), lpcvm::Exception<std::out_of_range>);
}

TEST(VMExecutorTest, InvalidCallOperandPreservesVariantErrorType) {
    const uint8_t bytecode[] = {F_CALL, 1};
    lpcvm::Execution code(bytecode, sizeof(bytecode));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(int32_t{0}); // Function indices must be uint32_t.
    EXPECT_THROW(code.execute(control, stack), lpcvm::Exception<std::bad_variant_access>);
}

TEST(VMExecutorTest, EntryErrorsAreWrapped) {
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    lpcvm::Execution empty;
    EXPECT_THROW(empty.execute(control, stack, 1), lpcvm::Exception<std::runtime_error>);
    const uint8_t bytecode[] = {F_RETURN, 0};
    lpcvm::Execution code(bytecode, sizeof(bytecode));
    EXPECT_THROW(code.execute(control, stack, 1), lpcvm::Exception<std::runtime_error>);
}

TEST(VMExecutorTest, ArgumentAdjustmentValidatesPlacementAndOperand) {
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    const uint8_t missing_operand[] = {F_ADJUST_ARGS};
    lpcvm::Execution truncated(missing_operand, sizeof(missing_operand));
    EXPECT_THROW(truncated.execute(control, stack), lpcvm::Exception<std::runtime_error>);
    const uint8_t misplaced[] = {F_PUSH_N, 1, F_ADJUST_ARGS, 0};
    lpcvm::Execution invalid(misplaced, sizeof(misplaced));
    EXPECT_THROW(invalid.execute(control, stack), lpcvm::Exception<std::runtime_error>);
    std::vector<uint8_t> loop;
    lpcvm::Bytecode generator(loop);
    generator.emit(F_ADJUST_ARGS, 0).emit(F_PUSH_N, 1).emit_jump_to(F_JUMP, 0);
    lpcvm::Execution repeated(loop.data(), loop.size());
    EXPECT_THROW(repeated.execute(control, stack), lpcvm::Exception<std::runtime_error>);
}

TEST(VMExecutorTest, ArgumentAdjustmentSupportsExtendedCounts) {
    const uint8_t bytecode[] = {
        F_EXTENDED_ARG, 1, F_ADJUST_ARGS, 0,
        F_LOAD_LOCAL, 0, F_RETURN, 1
    };
    lpcvm::Execution code(bytecode, sizeof(bytecode));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(int32_t{99});
    stack.push(int32_t{42});
    ASSERT_EQ(code.execute(control, stack, 1), 1);
    ASSERT_EQ(stack.size(), 2u);
    EXPECT_EQ(std::get<int32_t>(stack[0]), 99);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 42);
}

TEST(VMExecutorTest, VarargAdjustmentRequiresFormalSlotAndFabric) {
    for (uint32_t formal : {0u, 1u}) {
        std::vector<uint8_t> bytecode;
        lpcvm::Bytecode generator(bytecode);
        generator.emit(F_ADJUST_ARGS, oparg::ARGS_VARARG | formal);
        lpcvm::Execution code(bytecode.data(), bytecode.size());
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        EXPECT_THROW(code.execute(control, stack), lpcvm::Exception<std::runtime_error>);
    }
}

TEST(VMExecutorTest, KeywordCallRequiresMappingAndValidCount) {
    for (uint32_t count : {0u, 1u, 2u, 3u}) {
        std::vector<uint8_t> bytecode;
        lpcvm::Bytecode generator(bytecode);
        generator.emit(F_PUSH_FUNC, 0).emit(F_PUSH_N, 1)
            .emit(F_CALL, oparg::CALL_KEYWORDS | count);
        lpcvm::Execution code(bytecode.data(), bytecode.size());
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        EXPECT_THROW(code.execute(control, stack), lpcvm::Exception<std::runtime_error>);
    }
}

TEST(VMExecutorTest, RemoteCallReturnsToHostBytecodeWithoutAnObject) {
    auto fabric = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse("int value() { return 42; } void empty() {}"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    lpcvm::ObjectRef object = lpcvm::create_shared<LpcObject>(fabric, program);
    const uint8_t bytecode[] = {F_CALL_OTHER, 2, F_RETURN, 1};
    for (const auto* method : {"value", "empty"}) {
        lpcvm::Execution code(bytecode, sizeof(bytecode));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(int32_t{99});
        stack.push(object);
        stack.push(fabric->make_shared_string(method));
        ASSERT_EQ(code.execute(control, stack, 2), 1);
        ASSERT_EQ(stack.size(), 2u);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 99);
        if (std::string_view(method) == "value")
            EXPECT_EQ(std::get<uint32_t>(stack.top()), 42u);
        else
            EXPECT_TRUE(std::holds_alternative<std::monostate>(stack.top()));
        EXPECT_TRUE(control.empty());
        EXPECT_EQ(code.prog_, nullptr);
        EXPECT_FALSE(code.fabric_);
        EXPECT_FALSE(code.obj_ref_);
    }
}

TEST(VMExecutorTest, RemoteMethodCacheInvalidatesAndDoesNotRetainPrograms) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto other_runtime = std::make_shared<ManagedRuntime>();
    auto compile = [&](const std::shared_ptr<ManagedRuntime>& fabric, const char* source) {
        LpcCompiler compiler;
        compiler.use_fabric(fabric);
        EXPECT_TRUE(compiler.parse(source));
        return compiler.generate_code();
    };
    auto parent = compile(runtime, "int value() { return 1; } private int hidden() { return 9; }");
    auto replacement = compile(other_runtime, "int value() { return 2; } int missing() { return 3; }");
    ASSERT_TRUE(parent && replacement);
    auto child = std::make_shared<ObjectClass>(1);
    child->inherit_from(parent);
    lpcvm::ObjectRef target = lpcvm::create_shared<LpcObject>(runtime, child);
    lpcvm::ObjectRef other = lpcvm::create_shared<LpcObject>(other_runtime, replacement);
    const uint8_t bytecode[] = {F_CALL_OTHER, 2, F_RETURN, 1};
    auto call = [&](const lpcvm::ObjectRef& object, std::string_view name) {
        lpcvm::Execution code(bytecode, sizeof(bytecode));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(object);
        stack.push(runtime->make_shared_string(name));
        EXPECT_EQ(code.execute(control, stack, 2), 1);
        EXPECT_TRUE(control.empty());
        return std::get<uint32_t>(stack.top());
    };
    EXPECT_EQ(call(target, "value"), 1u);
    EXPECT_EQ(call(other, "value"), 2u);
    EXPECT_EQ(call(target, "value"), 1u);
    for (int i = 0; i < 2; ++i) {
        EXPECT_THROW(call(target, "hidden"), std::runtime_error);
        EXPECT_THROW(call(target, "missing"), std::runtime_error);
    }

    EXPECT_THROW(*parent = *replacement, std::runtime_error);
    EXPECT_EQ(call(target, "value"), 1u);
    EXPECT_EQ(call(other, "missing"), 3u);
    std::weak_ptr<ObjectClass> parent_lifetime = parent;
    std::weak_ptr<ObjectClass> child_lifetime = child;
    target.reset();
    child.reset();
    parent.reset();
    EXPECT_TRUE(child_lifetime.expired());
    EXPECT_TRUE(parent_lifetime.expired());
}

TEST(VMExecutorTest, MethodCachePublishesConsistentConcurrentEntries) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto compile = [&](const char* source) {
        LpcCompiler compiler;
        compiler.use_fabric(runtime);
        EXPECT_TRUE(compiler.parse(source));
        return compiler.generate_code();
    };
    auto first = compile("int value() { return 1; }");
    auto second = compile("int value() { return 2; }");
    ASSERT_TRUE(first && second);
    auto inherited = std::make_shared<ObjectClass>(2);
    inherited->inherit_from(first);
    std::atomic<bool> inconsistent{false};
    auto worker = [&](const std::shared_ptr<ObjectClass>& receiver, const ObjectClass* expected,
                      std::size_t offset) {
        for (int i = 0; i < 20000; ++i) {
            lpcvm::Execution entry;
            if (!runtime->lookup_lpc_method(receiver, "value", entry) ||
                entry.prog_ != expected || entry.var0_ != offset ||
                runtime->lookup_lpc_method(receiver, "missing", entry))
                inconsistent.store(true);
        }
    };
    std::thread a(worker, std::cref(inherited), first.get(), 2);
    std::thread b(worker, std::cref(second), second.get(), 0);
    a.join();
    b.join();
    EXPECT_FALSE(inconsistent.load());
}

TEST(VMExecutorTest, MethodCacheHandlesEvictionAndDistinctNames) {
    auto runtime = std::make_shared<ManagedRuntime>();
    std::string source;
    for (int i = 1; i <= 80; ++i)
        source += "int method" + std::to_string(i) + "() { return " + std::to_string(i) + "; }\n";
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(source));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    for (int pass = 0; pass < 2; ++pass) {
        for (int n = 1; n <= 80; ++n) {
            const int i = pass ? 81 - n : n;
            lpcvm::Execution entry(runtime);
            ASSERT_TRUE(runtime->lookup_lpc_method(program, "method" + std::to_string(i), entry));
            lpcvm::DataStack stack;
            lpcvm::ReturnStack control;
            ASSERT_EQ(entry.execute(control, stack), 1);
            EXPECT_EQ(std::get<uint32_t>(stack.top()), static_cast<uint32_t>(i));
        }
    }
}

TEST(VMExecutorTest, RemoteCallRejectsInvalidOperands) {
    auto fabric = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse("int value() { return 1; }"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    lpcvm::ObjectRef object = lpcvm::create_shared<LpcObject>(fabric, program);
    for (int scenario = 0; scenario < 11; ++scenario) {
        SCOPED_TRACE(scenario);
        std::vector<uint8_t> bytecode;
        lpcvm::Bytecode generator(bytecode);
        uint32_t count = 2;
        if (scenario == 0) count = 1;
        if (scenario == 1) count = 3;
        if (scenario == 2) count |= oparg::CALL_KEYWORDS;
        generator.emit(F_CALL_OTHER, count);
        if (scenario == 3) bytecode.pop_back(); // missing operand
        lpcvm::Execution code(bytecode.data(), bytecode.size());
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        if (scenario == 4) stack.push(int32_t{1});
        else if (scenario == 5) stack.push(lpcvm::ObjectRef{});
        else if (scenario == 6) stack.push(lpcvm::ObjectRef(lpcvm::create_shared<lpcvm::Object>(fabric)));
        else if (scenario == 10) {
            auto temporary = lpcvm::create_shared<LpcObject>(fabric, program);
            stack.push(lpcvm::ObjectHandle(temporary));
        } // the handle expires before dispatch
        else stack.push(object);
        if (scenario == 7) stack.push(int32_t{1});
        else if (scenario == 8) stack.push_temp_string("value");
        else stack.push(fabric->make_shared_string(scenario == 9 ? "missing" : "value"));
        EXPECT_THROW(code.execute(control, stack, 2), lpcvm::Exception<std::runtime_error>);
        EXPECT_TRUE(control.empty());
    }
}

TEST(VMExecutorTest, RemoteCallExceptionRetainsCalleeAndCallerFrames) {
    auto fabric = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    compiler.set_filename("remote.lpc");
    ASSERT_TRUE(compiler.parse("int fail() { return 1 / 0; }"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    lpcvm::ObjectRef object = lpcvm::create_shared<LpcObject>(fabric, program);
    const uint8_t bytecode[] = {F_CALL_OTHER, 2, F_RETURN, 1};
    lpcvm::Execution code(bytecode, sizeof(bytecode));
    lpcvm::ReturnStack control;
    control.push(nullptr, 7, 0, 0, nullptr, nullptr, {});
    lpcvm::DataStack stack;
    stack.push(object);
    stack.push(fabric->make_shared_string("fail"));
    try {
        code.execute(control, stack, 2);
        FAIL() << "Expected remote exception";
    } catch (const lpcvm::Exception<std::runtime_error>& error) {
        EXPECT_EQ(error.party(), object);
        EXPECT_EQ(error.source_file(), "remote.lpc");
        EXPECT_EQ(error.func_name(), "fail");
    }
    ASSERT_EQ(control.size(), 2u);
    EXPECT_EQ(control.top().call_slots, 2u);
    control.pop();
    EXPECT_EQ(control.top().fp, 7u);
}

TEST(VMExecutorTest, MissingArgumentIsVoid) {
    const uint8_t bytecode[] = {F_ADJUST_ARGS, 2, F_LOAD_LOCAL, 1, F_RETURN, 1};
    lpcvm::Execution code(bytecode, sizeof(bytecode));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(int32_t{42});
    ASSERT_EQ(code.execute(control, stack, 1), 1);
    ASSERT_EQ(stack.size(), 1u);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(stack.top()));
}

TEST(VMExecutorTest, ReturnUnderflow) {
    ManagedRuntime fabric;
    ConstTable consts(fabric);
    ObjectClass prog(0, &consts);
    std::vector<uint8_t> bytecode;
    lpcvm::Bytecode bgen(bytecode);
    bgen.emit(F_RETURN, 1);
    lpcvm::Execution code(bytecode.data(), bytecode.size(), &prog);

    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    EXPECT_THROW(code.execute(control, stack), std::runtime_error);
}

TEST(VMExecutorTest, ArgumentsPoppedUponReturn) {
    ManagedRuntime fabric;
    ConstTable consts(fabric);
    auto c1 = consts.find_or_add(int32_t{123});
    ObjectClass prog(0, &consts);

    std::vector<uint8_t> bytecode;
    lpcvm::Bytecode bgen(bytecode);
    bgen.emit(F_CONST_I4, c1)
        .emit(F_RETURN, 1);
    lpcvm::Execution code(bytecode.data(), bytecode.size(), &prog);

    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(SValue(int32_t{0})); // simulate an argument 0 on the stack
    EXPECT_NO_THROW(code.execute(control, stack, 1));
    EXPECT_EQ(stack.size(), 1); // arguments popped, returning 123 on top of the stack

    auto res = stack.pop();
    ASSERT_TRUE(std::holds_alternative<int32_t>(res));
    EXPECT_EQ(std::get<int32_t>(res), 123);
}

TEST(VMExecutorTest, ArgumentsPoppedImplicitReturn) {
    ManagedRuntime fabric;
    ConstTable consts(fabric);
    auto c1 = consts.find_or_add(int32_t{123});
    ObjectClass prog(0, &consts);
    std::vector<uint8_t> bytecode;
    lpcvm::Bytecode bgen(bytecode);
    bgen.emit(F_CONST_I4, c1);
    lpcvm::Execution code(bytecode.data(), bytecode.size(), &prog);

    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(SValue(int32_t{0})); // simulate an argument 0 on the stack
    stack.push(SValue(int32_t{1})); // simulate an argument 1 on the stack
    EXPECT_NO_THROW(code.execute(control, stack, 2));
    EXPECT_EQ(stack.size(), 0); // arguments popped, no return value on the stack
}

TEST(VMExecutorTest, StringConstantPreservesEmbeddedNullAndExtendedIndex) {
    auto fabric = std::make_shared<ManagedRuntime>();
    ConstTable consts(*fabric);
    for (int32_t i = 0; i < 260; ++i)
        consts.find_or_add(std::string_view(std::to_string(i)));
    const auto text = std::string_view("a\0b", 3);
    auto index = consts.find_or_add(text);
    ASSERT_GT(index & ConstPool::STRING_REF_INDEX_MASK, 255u);
    ObjectClass prog(0, &consts);
    std::vector<uint8_t> bytecode;
    lpcvm::Bytecode bgen(bytecode);
    bgen.emit(F_CONST_STR, index).emit(F_RETURN, 1);
    lpcvm::Execution code(fabric);
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    ASSERT_EQ(code.with_execution_context(fabric, bytecode.data(), bytecode.size(), &prog).execute(control, stack), 1);
    ASSERT_EQ(stack.size(), 1u);
    ASSERT_TRUE(std::holds_alternative<LpcStringRef>(stack.top()));
    EXPECT_EQ(std::get<LpcStringRef>(stack.top())->view(), text);
    EXPECT_EQ(std::get<LpcStringRef>(stack.top()), fabric->make_shared_string(text));
}

TEST(VMExecutorTest, StringConstantDoesNotRequireExecutionFabric) {
    ManagedRuntime fabric;
    ConstTable consts(fabric);
    auto index = consts.find_or_add(std::string_view("hello"));
    ObjectClass prog(0, &consts); // const table freezed as heap-allocated, no fabric dependency

    std::vector<uint8_t> bytecode;
    lpcvm::Bytecode bgen(bytecode);
    bgen.emit(F_CONST_STR, index).emit(F_RETURN, 1);

    lpcvm::Execution code(bytecode.data(), bytecode.size(), &prog);
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    ASSERT_EQ(code.execute(control, stack), 1);
    ASSERT_TRUE(std::holds_alternative<LpcStringRef>(stack.top()));
    EXPECT_EQ(std::get<LpcStringRef>(stack.top()), fabric.make_shared_string("hello"));
}

TEST(VMExecutorTest, StringConstantsUsePoolFabric) {
    class TrackingRuntime : public ManagedRuntime {
    public:
        int calls = 0;
        LpcStringRef make_shared_string(std::string_view value) override {
            ++calls;
            return ManagedRuntime::make_shared_string(value);
        }
    };
    auto runtime = std::make_shared<TrackingRuntime>();
    auto other_runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse("string f() { return \"hello\"; }"));
    auto prog = compiler.generate_code();
    ASSERT_NE(prog, nullptr);
    const auto index = compiler.get_consts()->find(std::string_view("hello"));
    ASSERT_NE(index, ConstPool::INVALID_INDEX);
    const auto interned = prog->const_pool()->fetch_string(index);
    const auto calls_after_compile = runtime->calls;
    EXPECT_GT(calls_after_compile, 0);
    lpcvm::Execution entry(other_runtime);
    ASSERT_TRUE(prog->lookup_method("f", &entry));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    ASSERT_EQ(entry.execute(control, stack), 1);
    EXPECT_EQ(runtime->calls, calls_after_compile);
    EXPECT_EQ(std::get<LpcStringRef>(stack.top())->view(), "hello");
    EXPECT_EQ(std::get<LpcStringRef>(stack.top()), interned);
    EXPECT_FALSE(std::get<LpcStringRef>(stack.top()) == other_runtime->make_shared_string("hello"));
}

TEST(VMExecutorTest, StoreGlobal) {
    ManagedRuntime fabric;
    ConstTable consts(fabric);
    auto c1 = consts.find_or_add(int32_t{123});
    ObjectClass prog(0, &consts);
    auto this_obj = lpcvm::create_shared<LpcObject>(nullptr, std::make_shared<ObjectClass>(1));

    std::vector<uint8_t> bytecode;
    lpcvm::Bytecode bgen(bytecode);
    bgen.emit(F_CONST_I4, c1)
        .emit(F_STORE_GLOBAL, 0)
        .emit(F_POP_N, 1)
        .emit(F_RETURN, 0);
    lpcvm::Execution code(bytecode.data(), bytecode.size(), &prog);

    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    EXPECT_NO_THROW(code.with_object(this_obj).execute(control, stack));
    EXPECT_EQ(stack.size(), 0);
    EXPECT_TRUE(this_obj->variable_at(0).value.index() != std::variant_npos);
    ASSERT_TRUE(std::holds_alternative<int32_t>(this_obj->variable_at(0).value));
    EXPECT_EQ(std::get<int32_t>(this_obj->variable_at(0).value), 123);
}

TEST(VMExecutorTest, StoreGlobalStringRetainsOwnershipAfterExecution) {
    auto this_obj = lpcvm::create_shared<LpcObject>(nullptr, std::make_shared<ObjectClass>(1));
    lpcvm::Sandbox sandbox("/mudlib");
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    const auto text = std::string_view("hello\0world", 11);
    stack.push(sandbox.make_shared_string(text));

    {
        std::vector<uint8_t> bytecode;
        lpcvm::Bytecode bgen(bytecode);
        bgen.emit(F_STORE_GLOBAL, 0).emit(F_RETURN, 1);
        lpcvm::Execution code(bytecode.data(), bytecode.size());
        ASSERT_EQ(code.with_object(this_obj).execute(control, stack, 1), 1);
        ASSERT_EQ(stack.size(), 1u);
        ASSERT_TRUE(std::holds_alternative<LpcStringRef>(this_obj->variable_at(0).value));
        ASSERT_TRUE(std::holds_alternative<LpcStringRef>(stack.top()));
        EXPECT_EQ(std::get<LpcStringRef>(this_obj->variable_at(0).value), std::get<LpcStringRef>(stack.top()));
        EXPECT_EQ(std::get<LpcStringRef>(this_obj->variable_at(0).value).use_count(), 3u);
    }

    stack.pop_n(1);
    EXPECT_EQ(sandbox.sweep_shared_strings(), 0u);
    EXPECT_EQ(std::get<LpcStringRef>(this_obj->variable_at(0).value)->view(), text);
    EXPECT_EQ(std::get<LpcStringRef>(this_obj->variable_at(0).value).use_count(), 2u);

    std::vector<uint8_t> bytecode;
    lpcvm::Bytecode bgen(bytecode);
    bgen.emit(F_LOAD_GLOBAL, 0).emit(F_RETURN, 1);
    lpcvm::Execution code(bytecode.data(), bytecode.size());
    ASSERT_EQ(code.with_object(this_obj).execute(control, stack), 1);
    EXPECT_EQ(std::get<LpcStringRef>(stack.top()), std::get<LpcStringRef>(this_obj->variable_at(0).value));
    this_obj->variable_at(0).value = std::monostate{};
    EXPECT_EQ(sandbox.sweep_shared_strings(), 0u);
    EXPECT_EQ(std::get<LpcStringRef>(stack.top())->view(), text);
    stack.pop_n(1);
    EXPECT_GT(sandbox.sweep_shared_strings(), 0u);
    EXPECT_EQ(sandbox.shared_string_allocation_size(), 0u);
}

TEST(VMExecutorTest, StoreGlobalStringReassignmentReleasesPreviousValue) {
    auto this_obj = lpcvm::create_shared<LpcObject>(nullptr, std::make_shared<ObjectClass>(1));
    lpcvm::Sandbox sandbox("/mudlib");
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    std::vector<uint8_t> bytecode;
    lpcvm::Bytecode bgen(bytecode);
    bgen.emit(F_STORE_GLOBAL, 0).emit(F_RETURN, 0);
    lpcvm::Execution code(bytecode.data(), bytecode.size());

    stack.push(sandbox.make_shared_string("first"));
    ASSERT_EQ(code.with_object(this_obj).execute(control, stack, 1), 0);
    ASSERT_TRUE(stack.empty());
    const auto first_bytes = sandbox.shared_string_allocation_size();

    // Reassign the same shared string without losing or leaking ownership.
    stack.push(this_obj->variable_at(0).value);
    ASSERT_EQ(code.with_object(this_obj).execute(control, stack, 1), 0);
    EXPECT_EQ(std::get<LpcStringRef>(this_obj->variable_at(0).value).use_count(), 2u);
    EXPECT_EQ(sandbox.sweep_shared_strings(), 0u);

    stack.push(sandbox.make_shared_string("second"));
    ASSERT_EQ(code.execute(control, stack, 1), 0);
    EXPECT_EQ(std::get<LpcStringRef>(this_obj->variable_at(0).value)->view(), "second");
    EXPECT_EQ(sandbox.sweep_shared_strings(), first_bytes);
    const auto second_bytes = sandbox.shared_string_allocation_size();

    stack.push(int32_t{42});
    ASSERT_EQ(code.execute(control, stack, 1), 0);
    EXPECT_EQ(std::get<int32_t>(this_obj->variable_at(0).value), 42);
    EXPECT_EQ(sandbox.sweep_shared_strings(), second_bytes);
    EXPECT_EQ(sandbox.shared_string_allocation_size(), 0u);
}

TEST(VMExecutorTest, LoadGlobal) {
    ManagedRuntime fabric;
    ConstTable consts(fabric);
    ObjectClass prog(0, &consts);
    auto this_obj = lpcvm::create_shared<LpcObject>(nullptr, std::make_shared<ObjectClass>(1));
    this_obj->variable_at(0).value = int32_t{123};

    std::vector<uint8_t> bytecode;
    lpcvm::Bytecode bgen(bytecode);
    bgen.emit(F_LOAD_GLOBAL, 0)
        .emit(F_RETURN, 1);
    lpcvm::Execution code(bytecode.data(), bytecode.size(), &prog);

    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    EXPECT_EQ(code.with_object(this_obj).execute(control, stack), 1);
    ASSERT_EQ(stack.size(), 1);
    auto res = stack.pop();
    ASSERT_TRUE(std::holds_alternative<int32_t>(res));
    EXPECT_EQ(std::get<int32_t>(res), 123);
}

TEST(VMExecutorTest, GlobalAccessRequiresObjectState) {
    ManagedRuntime fabric;
    ConstTable consts(fabric);
    auto value = consts.find_or_add(int32_t{123});
    ObjectClass prog(0, &consts);
    lpcvm::ReturnStack control;

    for (auto opcode : {F_LOAD_GLOBAL, F_STORE_GLOBAL}) {
        std::vector<uint8_t> bytecode;
        lpcvm::Bytecode bgen(bytecode);
        if (opcode == F_STORE_GLOBAL)
            bgen.emit(F_CONST_I4, value);
        bgen.emit(opcode, 0);
        lpcvm::Execution code(bytecode.data(), bytecode.size(), &prog);
        lpcvm::DataStack stack;

        EXPECT_THROW(code.execute(control, stack), std::runtime_error);
    }
}

TEST(VMExecutorTest, LoadAndStoreLocal) {
    ManagedRuntime fabric;
    ConstTable consts(fabric);
    auto local_value = consts.find_or_add(int32_t{99});
    ObjectClass prog(0, &consts);

    std::vector<uint8_t> bytecode;
    lpcvm::Bytecode bgen(bytecode);
    bgen.emit(F_PUSH_N, 1)
        .emit(F_CONST_I4, local_value)
        .emit(F_STORE_LOCAL, 1)
        .emit(F_POP_N, 1)
        .emit(F_LOAD_LOCAL, 0)
        .emit(F_LOAD_LOCAL, 1)
        .emit(F_RETURN, 2);
    lpcvm::Execution code(bytecode.data(), bytecode.size(), &prog);

    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(SValue(int32_t{777})); // caller's stack value before the frame
    stack.push(SValue(int32_t{13})); // argument at local index 0
    EXPECT_EQ(code.execute(control, stack, 1), 2);
    ASSERT_EQ(stack.size(), 3);

    auto local_res = stack.pop();
    ASSERT_TRUE(std::holds_alternative<int32_t>(local_res));
    EXPECT_EQ(std::get<int32_t>(local_res), 99);

    auto arg_res = stack.pop();
    ASSERT_TRUE(std::holds_alternative<int32_t>(arg_res));
    EXPECT_EQ(std::get<int32_t>(arg_res), 13);

    auto caller_value = stack.pop();
    ASSERT_TRUE(std::holds_alternative<int32_t>(caller_value));
    EXPECT_EQ(std::get<int32_t>(caller_value), 777);
}

TEST(VMExecutorTest, LoadLocalWhenDataStackGrows) {
    ManagedRuntime fabric;
    ConstTable consts(fabric);
    ObjectClass prog(0, &consts);

    std::vector<uint8_t> bytecode;
    lpcvm::Bytecode bgen(bytecode);
    bgen.emit(F_LOAD_LOCAL, 0)
        .emit(F_RETURN, 1);
    lpcvm::Execution code(bytecode.data(), bytecode.size(), &prog);

    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(SValue(int32_t{123}));
    for (int i = 1; i < 16; ++i)
        stack.push(SValue(int32_t{i}));

    EXPECT_EQ(code.execute(control, stack, 16), 1);
    ASSERT_EQ(stack.size(), 1);
    auto res = stack.pop();
    ASSERT_TRUE(std::holds_alternative<int32_t>(res));
    EXPECT_EQ(std::get<int32_t>(res), 123);
}

TEST(VMExecutorTest, IfElseJumps) {
    ManagedRuntime fabric;
    ConstTable consts(fabric);
    auto c0 = consts.find_or_add(int32_t{0});
    auto c1 = consts.find_or_add(int32_t{1});
    auto c2 = consts.find_or_add(int32_t{2});
    ObjectClass prog(0, &consts);

    for (auto cond : {c0, c1}) {
        std::vector<uint8_t> bytecode;
        lpcvm::Bytecode bgen(bytecode);
        bgen.emit(F_CONST_I4, cond);
        auto to_else = bgen.emit_jump(F_JUMP_IF_FALSE);
        bgen.emit(F_CONST_I4, c1);
        auto to_end = bgen.emit_jump(F_JUMP);
        bgen.patch_jump(to_else);
        bgen.emit(F_CONST_I4, c2);
        bgen.patch_jump(to_end);
        bgen.emit(F_RETURN, 1);

        lpcvm::Execution code(bytecode.data(), bytecode.size(), &prog);
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        EXPECT_NO_THROW(code.execute(control, stack));
        ASSERT_EQ(stack.size(), 1);
        EXPECT_EQ(std::get<int32_t>(stack.pop()), cond == c0 ? 2 : 1);
    }
}

TEST(VMExecutorTest, BackwardJump) {
    ManagedRuntime fabric;
    ConstTable consts(fabric);
    auto c1 = consts.find_or_add(int32_t{1});
    auto c3 = consts.find_or_add(int32_t{3});
    ObjectClass prog(0, &consts);

    // while (counter) counter = counter - 1;
    std::vector<uint8_t> bytecode;
    lpcvm::Bytecode bgen(bytecode);
    bgen.emit(F_PUSH_N, 1).emit(F_CONST_I4, c3).emit(F_STORE_LOCAL, 0).emit(F_POP_N, 1);
    auto loop = bgen.position();
    bgen.emit(F_LOAD_LOCAL, 0);
    auto to_end = bgen.emit_jump(F_JUMP_IF_FALSE);
    bgen.emit(F_LOAD_LOCAL, 0).emit(F_CONST_I4, c1).emit(F_BINARY_OP, oparg::SUB)
        .emit(F_STORE_LOCAL, 0).emit(F_POP_N, 1);
    bgen.emit_jump_to(F_JUMP, loop);
    bgen.patch_jump(to_end);
    bgen.emit(F_LOAD_LOCAL, 0).emit(F_RETURN, 1);

    lpcvm::Execution code(bytecode.data(), bytecode.size(), &prog);
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    EXPECT_NO_THROW(code.execute(control, stack));
    ASSERT_EQ(stack.size(), 1);
    EXPECT_EQ(std::get<int32_t>(stack.pop()), 0);
}

TEST(VMExecutorTest, SwapTemporaryStringsPreservesOwnership) {
    const uint8_t bytecode[] = {F_SWAP, 0, F_RETURN, 1};
    lpcvm::Execution code(bytecode, sizeof(bytecode));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push_temp_string("left");
    stack.push_temp_string("right");
    ASSERT_EQ(code.execute(control, stack, 2), 1);
    ASSERT_EQ(stack.size(), 1u);
    EXPECT_EQ(stack.top_string(), "left");
    stack.pop();
    EXPECT_TRUE(stack.empty());
}

TEST(VMExecutorTest, ArrayIndexValidation) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto array = runtime->make_container<LpcArrayRef>(1);
    for (const auto opcode : {F_LOAD_INDEX, F_STORE_INDEX}) {
        for (const SValue& index : {SValue(int32_t{-1}), SValue(uint64_t{1}),
                                  SValue(std::numeric_limits<uint64_t>::max())}) {
            const uint8_t bytecode[] = {opcode, 0, F_RETURN, 1};
            lpcvm::Execution code(runtime);
            code.with_execution_context(runtime, bytecode, sizeof(bytecode));
            lpcvm::ReturnStack control;
            lpcvm::DataStack stack;
            stack.push(array);
            stack.push(index);
            if (opcode == F_STORE_INDEX)
                stack.push(int32_t{42});
            EXPECT_THROW(code.execute(control, stack, stack.size()), std::out_of_range);
        }
        for (const SValue& target : {SValue(array), SValue(LpcArrayRef{}), SValue(int32_t{7})}) {
            const uint8_t bytecode[] = {opcode, 0, F_RETURN, 1};
            lpcvm::Execution code(runtime);
            code.with_execution_context(runtime, bytecode, sizeof(bytecode));
            lpcvm::ReturnStack control;
            lpcvm::DataStack stack;
            stack.push(target);
            stack.push(0.0); // floating-point indexes are rejected, even when integral
            if (opcode == F_STORE_INDEX)
                stack.push(int32_t{42});
            EXPECT_THROW(code.execute(control, stack, stack.size()), std::runtime_error);
        }
    }
}

TEST(VMExecutorTest, MappingIndexLoadsAndStores) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto mapping = runtime->make_container<LpcMappingRef>();
    auto array_key = runtime->make_container<LpcArrayRef>();
    for (const SValue& key : {SValue(int32_t{-1}), SValue(1.5), SValue(array_key),
                              SValue(mapping), SValue(std::monostate{})}) {
        for (uint8_t mode : {0, 1}) {
            const uint8_t bytes[] = {F_LOAD_INDEX, mode, F_RETURN, uint8_t(mode ? 3 : 1)};
            lpcvm::Execution code(runtime);
            code.with_execution_context(runtime, bytes, sizeof(bytes));
            lpcvm::ReturnStack control;
            lpcvm::DataStack stack;
            stack.push(mapping);
            stack.push(key);
            ASSERT_EQ(code.execute(control, stack, 2), mode ? 3 : 1);
            EXPECT_TRUE(std::holds_alternative<std::monostate>(stack.top()));
            EXPECT_EQ(mapping->size(), 0u);
        }
        const uint8_t bytes[] = {F_STORE_INDEX, 0, F_RETURN, 1};
        lpcvm::Execution code(runtime);
        code.with_execution_context(runtime, bytes, sizeof(bytes));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(mapping);
        stack.push(key);
        stack.push_temp_string("stored");
        ASSERT_EQ(code.execute(control, stack, 3), 1);
        EXPECT_EQ(stack.top_string(), "stored");
        ASSERT_NE(mapping->find({key}), nullptr);
        EXPECT_EQ(std::get<LpcStringRef>(mapping->find({key})->value)->view(), "stored");
        mapping->clear();
    }
}

TEST(VMExecutorTest, MappingIndexRejectsInvalidBytecode) {
    auto runtime = std::make_shared<ManagedRuntime>();
    for (const auto opcode : {F_LOAD_INDEX, F_STORE_INDEX}) {
        for (const auto& bytes : {std::vector<uint8_t>{opcode},
                                 std::vector<uint8_t>{opcode, 2},
                                 std::vector<uint8_t>{opcode, 0}}) {
            lpcvm::Execution code(runtime);
            code.with_execution_context(runtime, bytes.data(), bytes.size());
            lpcvm::ReturnStack control;
            lpcvm::DataStack stack;
            EXPECT_THROW(code.execute(control, stack), std::runtime_error);
        }
        const uint8_t bytes[] = {opcode, 0};
        lpcvm::Execution code(runtime);
        code.with_execution_context(runtime, bytes, sizeof(bytes));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(LpcMappingRef{});
        stack.push(int32_t{0});
        if (opcode == F_STORE_INDEX)
            stack.push(int32_t{42});
        EXPECT_THROW(code.execute(control, stack, stack.size()), std::runtime_error);
    }
}

TEST(VMExecutorTest, LoadingUnboundGlobalMountFails) {
    auto fabric = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse("int main() { return 0; }"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    const uint8_t bytecode[] = {F_LOAD_GLOBAL_MOUNT, 0};
    lpcvm::Execution code(fabric);
    code.with_execution_context(fabric, bytecode, sizeof(bytecode), program.get());
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    try {
        code.execute(control, stack);
        FAIL() << "Expected an unbound global mount error";
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "Global mount descriptor is unbound");
    }
}

TEST(VMExecutorTest, CallsAllocateAndReuseLexicalMountFrames) {
    class GlobalModule : public NativeModule {
    public:
        using NativeModule::NativeModule;
        std::string_view name() const override { return "global"; }
    };
    auto fabric = std::make_shared<ManagedRuntime>();
    auto global = fabric->emplace_object(lpcvm::create_shared<GlobalModule>(fabric));
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse(R"(
        mount ("global" => Global);
        int leaf(int fail) {
            mount ("leaf" => Leaf);
            if (fail) return 1 / 0;
            return 7;
        }
        int middle(int fail) {
            mount ("middle" => Middle);
            { mount ("a" => A, "b" => B); }
            return leaf(fail);
        }
        int root(int fail) {
            mount ("root" => Root, "other" => Other);
            middle(0);
            middle(0);
            return middle(fail);
        }
        void empty() {}
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    EXPECT_EQ(program->num_mounts(), 2u);
    EXPECT_EQ(lpcvm::ObjectHandle(std::get<lpcvm::ObjectRef>(program->get_global_mount(1))), global);
    EXPECT_EQ(program->get_method(0).num_mounts, 1u);
    EXPECT_EQ(program->get_method(1).num_mounts, 3u);
    EXPECT_EQ(program->get_method(2).num_mounts, 2u);
    EXPECT_EQ(program->get_method(3).num_mounts, 0u);

    lpcvm::Execution code(fabric);
    ASSERT_TRUE(program->lookup_method("root", &code));
    EXPECT_EQ(code.num_mounts_, 2u);
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(int32_t{0});
    EXPECT_EQ(code.execute(control, stack, 1), 1);
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 7u);
    EXPECT_EQ(code.mnt0_, 0u);
    EXPECT_TRUE(control.empty());
    stack.pop();

    stack.push(int32_t{1});
    EXPECT_THROW(code.execute(control, stack, 1), std::runtime_error);
    // The entry binding is preserved; saved frames record nested mount bases.
    EXPECT_EQ(code.mnt0_, 0u);
    ASSERT_EQ(control.size(), 2u);
    EXPECT_EQ(control.top().mbp, 2u);
    control.pop();
    EXPECT_EQ(control.top().mbp, 0u);
    ASSERT_TRUE(program->lookup_method("empty", &code));
    EXPECT_EQ(code.num_mounts_, 0u);
}

TEST(VMExecutorTest, RecursiveCallsHaveIndependentMountFrames) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        int recurse(int n) {
            mount ("a" => A, "b" => B);
            if (n) return recurse(n - 1);
            return 1 / 0;
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    lpcvm::Execution code(std::make_shared<ManagedRuntime>());
    ASSERT_TRUE(program->lookup_method("recurse", &code));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(int32_t{3});
    EXPECT_THROW(code.execute(control, stack, 1), std::runtime_error);
    EXPECT_EQ(code.mnt0_, 0u);
    ASSERT_EQ(control.size(), 3u);
    for (std::size_t base : {4u, 2u, 0u}) {
        EXPECT_EQ(control.top().mbp, base);
        control.pop();
    }
}

TEST(VMExecutorTest, MountAllocationChecksBaseOverflow) {
    const uint8_t bytecode[] = {F_RETURN, 0};
    lpcvm::Execution code(bytecode, sizeof(bytecode));
    code.mnt0_ = std::numeric_limits<std::size_t>::max();
    code.num_mounts_ = 1;
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    EXPECT_THROW(code.execute(control, stack), std::length_error);
    EXPECT_TRUE(control.empty());
}

TEST(VMExecutorTest, CatchInstructionsRejectMalformedOperands) {
    for (const auto& bytecode : std::vector<std::vector<uint8_t>>{
            {F_CATCH_BEGIN}, {F_CATCH_BEGIN, 2}, {F_CATCH_END},
            {F_CATCH_END, 0}, {F_CATCH_END, 1},
            {F_CATCH_BEGIN, 1, F_CATCH_END, 1}, // invalid end would resume at its operand
            {F_CATCH_BEGIN, 1, F_CATCH_END, 0, F_RETURN, 0}, // inside an operand
            {F_CATCH_BEGIN, 4, F_CATCH_END, 0, F_RETURN, 0, F_PUSH_N}}) { // incomplete target
        lpcvm::Execution code(bytecode.data(), bytecode.size());
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        EXPECT_THROW(code.execute(control, stack), std::runtime_error);
    }
}
