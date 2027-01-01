// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "config.hpp"
#include "ast_node.hpp"
#include "code_generator.hpp"
#include "lpc_compiler.hpp"
#include "object_class.hpp"
#include "object_state.hpp"
#include "vm_executor.hpp"
#include "vm_opcodes.hpp"
#include "fabric.hpp"
#include <gtest/gtest.h>
#include <limits>

static int64_t numeric_value(const SValue& value) {
    return std::visit([](const auto& item) -> int64_t {
        if constexpr (std::is_integral_v<std::decay_t<decltype(item)>>)
            return static_cast<int64_t>(item);
        ADD_FAILURE() << "Expected an integer";
        return -1;
    }, value);
}

TEST(LpcCompilerTest, FunctionMountCountFitsBinding) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse("void f() {}"));
    ASSERT_NE(compiler.generate_code(), nullptr);
    auto entry = compiler.get_globals()->lookup("f");
    ASSERT_TRUE(entry);
    AST::FunctionDef function{
        std::make_unique<ASTNode>(AST::FunctionDecl{
            entry, std::make_unique<ASTNode>(AST::ParameterList{})}),
        std::make_unique<ASTNode>(AST::Block{
            0, std::make_unique<ASTNode>(AST::List{})}),
        std::numeric_limits<uint16_t>::max()
    };
    VirtualTable table(compiler.get_consts()->freeze(), 1);
    std::vector<uint8_t> bytecode;
    lpcvm::Bytecode codegen(bytecode);
    LpcCompiler::FunctionBuilder builder(compiler, codegen, table);
    ASSERT_NO_THROW(builder.build(function));
    EXPECT_EQ(table[0].num_mounts, std::numeric_limits<uint16_t>::max());
    ++function.num_mounts;
    EXPECT_THROW(builder.build(function), std::length_error);
}

TEST(LpcCompilerTest, VirtualTableRejectsInconsistentStringInterning) {
    class UninternedRuntime : public ManagedRuntime {
    public:
        LpcStringRef make_shared_string(std::string_view value) override {
            return allocate_shared_string(value);
        }
    };
    auto runtime = std::make_shared<UninternedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse("int value() { return 0; }"));
    EXPECT_EQ(compiler.generate_code(), nullptr);
    ASSERT_FALSE(compiler.messages().empty());
    EXPECT_NE(compiler.messages().back().text.find("consistent fabric string interning"),
              std::string::npos);
}

TEST(LpcCompilerTest, CompiledClassesHaveConstantPools) {
    auto runtime = std::make_shared<ManagedRuntime>();
    for (const char* source : {"", "int value() { return 1; }"}) {
        LpcCompiler compiler;
        compiler.use_fabric(runtime);
        ASSERT_TRUE(compiler.parse(source));
        auto program = compiler.generate_code();
        ASSERT_NE(program, nullptr);
        ASSERT_NE(program->const_pool(), nullptr);
        EXPECT_EQ(program->fabric(), runtime.get());
    }
}

TEST(LpcCompilerTest, ChangingFabricReleasesOldConstantTableFirst) {
    struct TrackingRuntime : ManagedRuntime {
        explicit TrackingRuntime(uint32_t& count) : count(count) {}
        ~TrackingRuntime() override { count = tracked.use_count(); }
        uint32_t& count;
        LpcStringRef tracked;
    };
    uint32_t count_at_destruction = 0;
    auto first = std::make_shared<TrackingRuntime>(count_at_destruction);
    auto second = std::make_shared<ManagedRuntime>();
    first->tracked = first->make_shared_string("tracked");
    LpcCompiler compiler;
    compiler.use_fabric(first);
    ASSERT_TRUE(compiler.parse("string value() { return \"tracked\"; }"));
    ASSERT_GE(first->tracked.use_count(), 3u);
    first.reset();
    compiler.use_fabric(second);
    EXPECT_EQ(count_at_destruction, 2u);
    ASSERT_TRUE(compiler.parse("int value() { return 1; }"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    EXPECT_EQ(program->fabric(), second.get());
}

TEST(LpcCompilerTest, RejectsTooManyFunctionMounts) {
    std::string source = "void f() { mount (";
    for (uint32_t i = 0; i <= std::numeric_limits<uint16_t>::max(); ++i) {
        if (i)
            source += ',';
        source += "\"local\" => M" + std::to_string(i);
    }
    source += "); }";
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(source));
    EXPECT_EQ(compiler.generate_code(), nullptr);
    ASSERT_FALSE(compiler.messages().empty());
    EXPECT_NE(compiler.messages().back().text.find("Too many function-local mounts"), std::string::npos);
}

TEST(LpcCompilerTest, DeclarationInitializerMountCountFitsBinding) {
    std::string source = "mixed value = catch { mount (";
    for (uint32_t i = 0; i < std::numeric_limits<uint16_t>::max(); ++i) {
        if (i)
            source += ',';
        source += "\"local\" => M" + std::to_string(i);
    }
    LpcCompiler at_limit;
    ASSERT_TRUE(at_limit.parse(source + "); };"));
    auto program = at_limit.generate_code();
    ASSERT_NE(program, nullptr) << (at_limit.messages().empty() ? "" : at_limit.messages().back().text);
    VirtualTable::Binding initializer{};
    ASSERT_TRUE(program->lookup_initializer(initializer));
    EXPECT_EQ(initializer.num_mounts, std::numeric_limits<uint16_t>::max());

    source += ",\"local\" => overflow); };";
    LpcCompiler over_limit;
    ASSERT_TRUE(over_limit.parse(source));
    EXPECT_EQ(over_limit.generate_code(), nullptr);
    ASSERT_FALSE(over_limit.messages().empty());
    EXPECT_NE(over_limit.messages().back().text.find("Too many declaration initializer mounts"),
              std::string::npos);
}

TEST(LpcCompilerTest, InheritancePathFitsBinding) {
    VirtualTable::Binding binding{};
    binding.set_inheriting(-1);
    EXPECT_EQ(binding.inheriting, -1);
    binding.set_inheriting(std::numeric_limits<int16_t>::max());
    EXPECT_EQ(binding.inheriting, std::numeric_limits<int16_t>::max());
    EXPECT_THROW(binding.set_inheriting(int32_t{std::numeric_limits<int16_t>::max()} + 1),
                 std::length_error);
    EXPECT_THROW(binding.set_inheriting(65535), std::length_error);
    EXPECT_THROW(binding.set_inheriting(65536), std::length_error);
    EXPECT_EQ(binding.inheriting, std::numeric_limits<int16_t>::max());
    EXPECT_THROW(binding.set_inheriting(-2), std::length_error);
}

TEST(LpcCompilerTest, RejectsTooManyDirectInheritances) {
    std::string source;
    for (int32_t i = 0; i <= std::numeric_limits<int16_t>::max(); ++i)
        source += "inherit \"base\";\n";
    for (const auto* expected : {"Inheritance blueprint not found", "Too many direct inheritances"}) {
        SCOPED_TRACE(expected);
        LpcCompiler compiler;
        compiler.use_fabric(std::make_shared<ManagedRuntime>());
        ASSERT_TRUE(compiler.parse(source));
        EXPECT_EQ(compiler.generate_code(), nullptr);
        ASSERT_FALSE(compiler.messages().empty());
        EXPECT_NE(compiler.messages().back().text.find(expected), std::string::npos);
        source += "inherit \"base\";\n";
    }
}

TEST(CodeGeneratorTest, ArgumentWidthBoundaries) {
    struct TestCase {
        uint32_t argument;
        std::vector<uint8_t> expected;
    };
    for (const auto& test : {
        TestCase{0, {F_RETURN, 0}},
        TestCase{0xff, {F_RETURN, 0xff}},
        TestCase{0x100, {F_EXTENDED_ARG, 1, F_RETURN, 0}},
        TestCase{0xffff, {F_EXTENDED_ARG, 0xff, F_RETURN, 0xff}},
        TestCase{0x10000, {F_EXTENDED_ARG, 1, F_EXTENDED_ARG, 0, F_RETURN, 0}},
        TestCase{0xffffff, {F_EXTENDED_ARG, 0xff, F_EXTENDED_ARG, 0xff, F_RETURN, 0xff}},
        TestCase{0x1000000, {F_EXTENDED_ARG, 1, F_EXTENDED_ARG, 0,
            F_EXTENDED_ARG, 0, F_RETURN, 0}},
        TestCase{0xffffffff, {F_EXTENDED_ARG, 0xff, F_EXTENDED_ARG, 0xff,
            F_EXTENDED_ARG, 0xff, F_RETURN, 0xff}},
    }) {
        SCOPED_TRACE(test.argument);
        std::vector<uint8_t> bytecode{F_RETURN, 0};
        auto expected = bytecode;
        expected.insert(expected.end(), test.expected.begin(), test.expected.end());
        lpcvm::Bytecode generator(bytecode);
        EXPECT_EQ(&generator.emit(F_RETURN, test.argument), &generator);
        EXPECT_EQ(bytecode, expected);
        EXPECT_EQ(bytecode.size() % 2, 0);
    }
}

TEST(CodeGeneratorTest, GeometricCapacityGrowth) {
    std::vector<uint8_t> bytecode;
    bytecode.reserve(3);
    lpcvm::Bytecode generator(bytecode);
    std::size_t allocations = 0;
    for (std::size_t instruction = 0; instruction < 4096; ++instruction) {
        const auto capacity = bytecode.capacity();
        generator.emit(F_RETURN, 0xffffffff);
        if (bytecode.capacity() != capacity) {
            ++allocations;
            EXPECT_GE(bytecode.capacity(), capacity * 2);
            EXPECT_EQ(bytecode.capacity() % 64, 0);
        }
    }
    EXPECT_LE(allocations, 10);
    ASSERT_EQ(bytecode.size(), 4096 * 8);
    const std::vector<uint8_t> expected{F_EXTENDED_ARG, 0xff, F_EXTENDED_ARG, 0xff,
        F_EXTENDED_ARG, 0xff, F_RETURN, 0xff};
    for (std::size_t offset = 0; offset < bytecode.size(); ++offset)
        ASSERT_EQ(bytecode[offset], expected[offset % expected.size()]);
}

TEST(CodeGeneratorTest, ReusesReservedCapacity) {
    std::vector<uint8_t> bytecode;
    bytecode.reserve(128);
    const auto storage = bytecode.data();
    const auto capacity = bytecode.capacity();
    lpcvm::Bytecode generator(bytecode);
    for (std::size_t instruction = 0; instruction < 16; ++instruction)
        generator.emit(F_RETURN, 0xffffffff);
    EXPECT_EQ(bytecode.data(), storage);
    EXPECT_EQ(bytecode.capacity(), capacity);
    EXPECT_EQ(bytecode.size(), 128);
}

TEST(CodeGeneratorTest, StringConcatenationEmissionModes) {
    struct TestCase {
        const char* source;
        bool eligible;
    };
    for (const auto& test : {
        TestCase{R"(string f() { string left = "a"; string right = "b";
            return left + right + left; })", true},
        TestCase{R"(string f() { return "a" + ("b" + "a"); })", true},
        TestCase{R"(string f() { mixed left = "a"; mixed right = "b";
            return left + right + left; })", false},
        TestCase{R"(string identity(string value) { return value; }
            string f() { string left = "a"; string right = "b";
                return identity(left) + right + left; })", false}
    }) {
        for (int mode : {0, 1, 2}) {
            const bool accumulator = mode != 0;
            SCOPED_TRACE(::testing::Message() << test.source << " " << mode);
            LpcCompiler compiler;
            ASSERT_TRUE(compiler.parse(test.source));
            lpcvm::CodeGenerationOptions options;
            options.use_string_accumulator = accumulator;
            auto program = mode == 2 ? compiler.generate_code() :
                compiler.generate_code(options);
            ASSERT_NE(program, nullptr);
            lpcvm::Execution code(std::make_shared<ManagedRuntime>());
            ASSERT_TRUE(program->lookup_method("f", &code));
            std::size_t begins = 0;
            std::size_t appends = 0;
            std::size_t finishes = 0;
            std::size_t additions = 0;
            for (std::size_t offset = 0; offset < code.length(); offset += 2) {
                begins += code.start_[offset] == F_STR_BEGIN;
                appends += code.start_[offset] == F_STR_APPEND;
                finishes += code.start_[offset] == F_STR_FINISH;
                additions += code.start_[offset] == F_BINARY_OP && code.start_[offset + 1] == oparg::ADD;
            }
            const bool optimized = accumulator && test.eligible;
            EXPECT_EQ(begins, optimized ? 1u : 0u);
            EXPECT_EQ(appends, optimized ? 2u : 0u);
            EXPECT_EQ(finishes, optimized ? 1u : 0u);
            EXPECT_EQ(additions, optimized ? 0u : 2u);
            lpcvm::ReturnStack control;
            lpcvm::DataStack stack;
            stack.push_temp_string("caller");
            ASSERT_EQ(code.execute(control, stack), 1);
            ASSERT_EQ(stack.size(), 2u);
            EXPECT_EQ(stack.fetch_temp_string(0), "caller");
            EXPECT_EQ(stack.fetch_temp_string(1), "aba");
            EXPECT_TRUE(control.empty());
        }
    }
}

TEST(CodeGeneratorTest, LocalStringBufferEmission) {
    auto fabric = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse(R"(int count; string f() {
        string left = "a"; string right = "b"; int n = 1; string result;
        result = left + right; result = result + left; result += ""; count = n; return result; })"));
    for (bool buffer : {false, true}) {
        for (bool accumulator : {false, true}) {
            SCOPED_TRACE(::testing::Message() << buffer << " " << accumulator);
            lpcvm::CodeGenerationOptions options;
            options.use_string_accumulator = accumulator;
            options.use_local_string_buffer = buffer;
            auto program = compiler.generate_code(options);
            ASSERT_NE(program, nullptr);
            lpcvm::Execution code(fabric);
            ASSERT_TRUE(program->lookup_method("f", &code));
            std::size_t buffer_stores = 0;
            std::size_t buffer_finishes = 0;
            std::size_t local_stores = 0;
            for (std::size_t offset = 0; offset < code.length(); offset += 2) {
                buffer_stores += code.start_[offset] == F_STORE_LOCAL_BUFFER;
                buffer_finishes += code.start_[offset] == F_STR_FINISH_LOCAL;
                local_stores += code.start_[offset] == F_STORE_LOCAL;
            }
            const bool finish_local = buffer && accumulator;
            EXPECT_EQ(buffer_finishes, finish_local ? 3u : 0u);
            EXPECT_EQ(buffer_stores, !buffer ? 0u : finish_local ? 2u : 5u);
            EXPECT_EQ(local_stores, buffer ? 1u : 6u);
            auto receiver = lpcvm::create_shared<LpcObject>(code.fabric_, program);
            code.with_object(receiver);
            lpcvm::ReturnStack control;
            lpcvm::DataStack stack;
            ASSERT_EQ(code.execute(control, stack), 1);
            ASSERT_EQ(stack.size(), 1u);
            EXPECT_EQ(stack.top_string(), "aba");
            EXPECT_EQ(std::holds_alternative<LpcBufferRef>(stack.top()), buffer);
        }
    }
}

TEST(LpcCompilerTest, ContainmentExpressionsMoveReadAndTest) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        mixed f(object obj, object env) { return ({ ^obj = env, ^obj, obj in env }); }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto fabric = std::make_shared<ManagedRuntime>();
    auto object = lpcvm::create_shared<LpcObject>(fabric, nullptr);
    auto environment = lpcvm::create_shared<LpcObject>(fabric, nullptr);
    const lpcvm::ObjectHandle object_handle(object), environment_handle(environment);
    lpcvm::Execution code(fabric);
    ASSERT_TRUE(program->lookup_method("f", &code));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(object_handle);
    stack.push(environment_handle);
    ASSERT_EQ(code.execute(control, stack, 2), 1);
    auto result = std::get<LpcArrayRef>(stack.top());
    ASSERT_EQ(result->size(), 3u);
    EXPECT_EQ(std::get<lpcvm::ObjectHandle>((*result)[0].value), environment_handle);
    EXPECT_EQ(std::get<lpcvm::ObjectHandle>((*result)[1].value), environment_handle);
    EXPECT_EQ(std::get<int32_t>((*result)[2].value), 1);
    EXPECT_EQ(object->get_environment(), environment_handle);
    EXPECT_TRUE(control.empty());
}

TEST(LpcCompilerTest, ContainmentHandlesFailuresAndDirectMembership) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        object environment(mixed obj) { return ^obj; }
        int contains(mixed obj, mixed env) { return obj in env; }
        mixed move(mixed obj, mixed env) { return catch (^obj = env); }
        mixed bad_environment(mixed obj) { return catch (^obj); }
        mixed bad_contains(mixed obj, mixed env) { return catch (obj in env); }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto fabric = std::make_shared<ManagedRuntime>();
    auto other_fabric = std::make_shared<ManagedRuntime>();
    auto root = lpcvm::create_shared<LpcObject>(fabric, nullptr);
    auto child = lpcvm::create_shared<LpcObject>(fabric, nullptr);
    auto grandchild = lpcvm::create_shared<LpcObject>(fabric, nullptr);
    auto destination = lpcvm::create_shared<LpcObject>(fabric, nullptr);
    auto foreign = lpcvm::create_shared<LpcObject>(other_fabric, nullptr);
    const lpcvm::ObjectHandle root_handle(root), child_handle(child), grandchild_handle(grandchild), foreign_handle(foreign);
    const lpcvm::ObjectHandle destination_handle(destination);
    ASSERT_TRUE(move_object(child_handle, root_handle));
    ASSERT_TRUE(move_object(grandchild_handle, child_handle));
    lpcvm::ObjectHandle expired;
    {
        auto temporary = lpcvm::create_shared<LpcObject>(fabric, nullptr);
        expired = lpcvm::ObjectHandle(temporary);
    }
    const auto run = [&](const char* name, std::initializer_list<SValue> arguments) -> SValue {
        lpcvm::Execution code(fabric);
        EXPECT_TRUE(program->lookup_method(name, &code));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(int32_t{123});
        for (const auto& argument : arguments)
            stack.push(argument);
        EXPECT_EQ(code.execute(control, stack, arguments.size()), 1);
        EXPECT_EQ(stack.size(), 2u);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 123);
        EXPECT_TRUE(control.empty());
        return stack.pop();
    };
    EXPECT_EQ(std::get<lpcvm::ObjectHandle>(run("environment", {grandchild_handle})), child_handle);
    EXPECT_FALSE(std::get<lpcvm::ObjectHandle>(run("environment", {root_handle})));
    EXPECT_FALSE(std::get<lpcvm::ObjectHandle>(run("environment", {expired})));
    EXPECT_EQ(std::get<int32_t>(run("contains", {child_handle, root_handle})), 1);
    EXPECT_EQ(std::get<int32_t>(run("contains", {grandchild_handle, root_handle})), 0);
    EXPECT_EQ(std::get<int32_t>(run("contains", {root_handle, root_handle})), 0);
    EXPECT_EQ(std::get<int32_t>(run("contains", {expired, root_handle})), 0);
    EXPECT_EQ(std::get<int32_t>(run("contains", {child_handle, expired})), 0);
    EXPECT_TRUE(std::holds_alternative<LpcMappingRef>(run("bad_environment", {int32_t{0}})));
    EXPECT_TRUE(std::holds_alternative<LpcMappingRef>(run("bad_contains", {int32_t{0}, root_handle})));
    EXPECT_TRUE(std::holds_alternative<LpcMappingRef>(run("bad_contains", {child_handle, int32_t{0}})));
    for (const auto& arguments : {
        std::initializer_list<SValue>{child_handle, child_handle},
        std::initializer_list<SValue>{root_handle, grandchild_handle},
        std::initializer_list<SValue>{child_handle, foreign_handle},
        std::initializer_list<SValue>{expired, root_handle},
        std::initializer_list<SValue>{child_handle, expired},
        std::initializer_list<SValue>{int32_t{1}, root_handle},
        std::initializer_list<SValue>{child_handle, int32_t{1}}
    }) {
        EXPECT_TRUE(std::holds_alternative<LpcMappingRef>(run("move", arguments)));
        EXPECT_EQ(child->get_environment(), root_handle);
        EXPECT_EQ(grandchild->get_environment(), child_handle);
    }
    EXPECT_TRUE(std::holds_alternative<int32_t>(run("move", {child_handle, root_handle})));
    EXPECT_TRUE(std::holds_alternative<int32_t>(run("move", {child_handle, destination_handle})));
    EXPECT_EQ(child->get_environment(), destination_handle);
    EXPECT_FALSE(root->get_first_inventory());
    EXPECT_EQ(destination->get_first_inventory(), child_handle);
    EXPECT_EQ(grandchild->get_environment(), child_handle);
}

TEST(LpcCompilerTest, ForeachObjectInventoryAndComprehension) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(R"(
        mixed collect(object room, object excluded) {
            object item;
            int calls = 0;
            mixed items = ({ item foreach item in (calls++, room) if item != excluded });
            int count = 0;
            foreach (object child in (calls++, room)) {
                if (child == excluded) continue;
                count++;
            }
            return ({items, count, calls});
        }
        int nested_loops(object room) {
            int count = 0;
            foreach (object outer in room) {
                foreach (object inner in room) { count++; break; }
            }
            return count;
        }
        mixed invalid_pair(object room) {
            int index = 7; object item;
            mixed error = catch { foreach (index, item in room) index = 0; };
            return ({error, index});
        }
        int destroy_room(object room) {
            int count = 0;
            foreach (object item in room) {
                count++;
                destruct room;
            }
            return count;
        }
        int destroy_child(object room, object victim) {
            int count = 0;
            foreach (object item in room) {
                count++;
                if (count == 1) destruct victim;
            }
            return count;
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    const auto run = [&](const char* method, std::initializer_list<SValue> args) -> SValue {
        lpcvm::Execution entry(runtime);
        EXPECT_TRUE(program->lookup_method(method, &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(int32_t{77});
        for (const auto& arg : args)
            stack.push(arg);
        EXPECT_EQ(entry.execute(control, stack, args.size()), 1);
        EXPECT_EQ(stack.size(), 2u);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 77);
        EXPECT_TRUE(control.empty());
        return stack.pop();
    };
    auto room = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    auto first = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    auto second = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    auto nested = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    const lpcvm::ObjectHandle hr(room), h1(first), h2(second), hn(nested);
    ASSERT_TRUE(move_object(h1, hr));
    ASSERT_TRUE(move_object(h2, hr));
    ASSERT_TRUE(move_object(hn, h1));
    auto result = std::get<LpcArrayRef>(run("collect", {hr, h2}));
    auto items = std::get<LpcArrayRef>((*result)[0].value);
    ASSERT_EQ(items->size(), 1u);
    EXPECT_EQ(std::get<lpcvm::ObjectHandle>((*items)[0].value), h1);
    EXPECT_EQ(numeric_value((*result)[1].value), 1);
    EXPECT_EQ(numeric_value((*result)[2].value), 2);
    EXPECT_EQ(numeric_value(run("nested_loops", {hr})), 2);
    auto error = std::get<LpcArrayRef>(run("invalid_pair", {hr}));
    EXPECT_TRUE(std::holds_alternative<LpcMappingRef>((*error)[0].value));
    EXPECT_EQ(numeric_value((*error)[1].value), 7);
    lpcvm::ObjectHandle expired;
    {
        auto temporary = lpcvm::create_shared<LpcObject>(runtime, nullptr);
        expired = lpcvm::ObjectHandle(temporary);
    }
    result = std::get<LpcArrayRef>(run("collect", {expired, h2}));
    EXPECT_EQ(std::get<LpcArrayRef>((*result)[0].value)->size(), 0u);
    EXPECT_EQ(numeric_value((*result)[1].value), 0);

    auto named = LpcObject::create(runtime, "foreach-room", nullptr);
    auto named_ref = *named.lock();
    ASSERT_TRUE(move_object(h1, named));
    ASSERT_TRUE(move_object(h2, named));
    EXPECT_EQ(numeric_value(run("destroy_room", {named})), 1);
    EXPECT_FALSE(named_ref->get_first_inventory());
    EXPECT_FALSE(first->get_environment());
    EXPECT_FALSE(second->get_environment());
    auto named_victim = LpcObject::create(runtime, "foreach-victim", nullptr);
    auto victim_ref = *named_victim.lock();
    ASSERT_TRUE(move_object(named_victim, hr));
    ASSERT_TRUE(move_object(h2, hr));
    EXPECT_EQ(numeric_value(run("destroy_child", {hr, named_victim})), 1);
    EXPECT_FALSE(victim_ref->get_environment());
    EXPECT_EQ(room->get_first_inventory(), h2);
    auto expiring = LpcObject::create(runtime, "foreach-expiring-room", nullptr);
    ASSERT_TRUE(move_object(h1, expiring));
    ASSERT_TRUE(move_object(h2, expiring));
    EXPECT_EQ(numeric_value(run("destroy_room", {expiring})), 1);
    EXPECT_TRUE(expiring.expired());
}

TEST(LpcCompilerTest, ForeachObjectInventoryObservesMoves) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(R"(
        mixed move_during_loop(object room, object other, object trigger,
                               object removed, object added) {
            mapping seen = ([]); int count = 0;
            foreach (object item in room) {
                if (seen[item]) return ({-1, seen});
                seen[item] = 1; count++;
                if (item == trigger) {
                    ^item = other; ^item = room;
                    ^removed = other; ^added = room;
                }
            }
            return ({count, seen});
        }
        mixed move_during_filter(object room, object trigger, object added) {
            object item;
            return ({ item foreach item in room
                if (item == trigger ? (^added = room, 1) : 1) });
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    const auto run = [&](const char* method, std::initializer_list<SValue> args) {
        lpcvm::Execution entry(runtime);
        EXPECT_TRUE(program->lookup_method(method, &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        for (const auto& arg : args)
            stack.push(arg);
        EXPECT_EQ(entry.execute(control, stack, args.size()), 1);
        EXPECT_TRUE(control.empty());
        return std::get<LpcArrayRef>(stack.top());
    };
    auto room = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    auto other = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    auto trigger = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    auto removed = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    auto tail = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    auto added = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    const lpcvm::ObjectHandle hr(room), ho(other), ht(trigger), hm(removed), hl(tail), ha(added);
    ASSERT_TRUE(move_object(hl, hr));
    ASSERT_TRUE(move_object(hm, hr));
    ASSERT_TRUE(move_object(ht, hr));
    ASSERT_TRUE(move_object(ha, ho));
    const auto result = run("move_during_loop", {hr, ho, ht, hm, ha});
    EXPECT_EQ(numeric_value((*result)[0].value), 3);
    const auto seen = std::get<LpcMappingRef>((*result)[1].value);
    EXPECT_NE(seen->find({ht}), nullptr);
    EXPECT_NE(seen->find({hl}), nullptr);
    EXPECT_NE(seen->find({ha}), nullptr);
    EXPECT_EQ(seen->find({hm}), nullptr);

    ASSERT_TRUE(move_object(ha, ho));
    ASSERT_TRUE(move_object(ht, ho));
    ASSERT_TRUE(move_object(ht, hr));
    const auto filtered = run("move_during_filter", {hr, ht, ha});
    ASSERT_EQ(filtered->size(), 3u);
    std::size_t count_added = 0;
    for (std::size_t i = 0; i < filtered->size(); ++i)
        count_added += std::get<lpcvm::ObjectHandle>((*filtered)[i].value) == ha;
    EXPECT_EQ(count_added, 1u);
    auto isolated = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    const lpcvm::ObjectHandle hi(isolated);
    ASSERT_TRUE(move_object(ht, hi));
    ASSERT_TRUE(move_object(ha, ho));
    const auto added_after_last = run("move_during_filter", {hi, ht, ha});
    EXPECT_EQ(added_after_last->size(), 2u);
    added.reset();
    EXPECT_TRUE(ha.expired());
    EXPECT_TRUE(std::get<lpcvm::ObjectHandle>((*filtered)[0].value).identity());
}

TEST(LpcCompilerTest, ContainmentOperandEvaluationOrder) {
    auto fabric = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse(R"(
        int calls;
        object mark(object obj, int digit) { calls = calls * 10 + digit; return obj; }
        mixed f(object obj, object env) {
            calls = 0;
            mixed moved = ^mark(obj, 2) = mark(env, 1);
            int member = mark(obj, 3) in mark(env, 4);
            return ({moved, member, calls});
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto object = lpcvm::create_shared<LpcObject>(fabric, nullptr);
    auto environment = lpcvm::create_shared<LpcObject>(fabric, nullptr);
    const lpcvm::ObjectHandle object_handle(object), environment_handle(environment);
    lpcvm::Execution code(fabric);
    ASSERT_TRUE(program->lookup_method("f", &code));
    auto receiver = lpcvm::create_shared<LpcObject>(fabric, program);
    code.with_object(receiver);
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(object_handle);
    stack.push(environment_handle);
    ASSERT_EQ(code.execute(control, stack, 2), 1);
    auto result = std::get<LpcArrayRef>(stack.top());
    ASSERT_EQ(result->size(), 3u);
    EXPECT_EQ(std::get<lpcvm::ObjectHandle>((*result)[0].value), environment_handle);
    EXPECT_EQ(std::get<int32_t>((*result)[1].value), 1);
    std::visit([](const auto& value) {
        if constexpr (std::is_arithmetic_v<std::decay_t<decltype(value)>>)
            EXPECT_EQ(value, 1234);
        else
            ADD_FAILURE() << "Expected numeric result";
    }, (*result)[2].value);
    EXPECT_TRUE(control.empty());
}

TEST(LpcCompilerTest, EnvironmentCompoundAssignmentsAreRejected) {
    for (const auto* source : {
        "void f(object obj, object env) { ^obj += env; }",
        "void f(object obj) { ++^obj; }",
        "void f(object obj) { (^obj)++; }"
    }) {
        SCOPED_TRACE(source);
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(source));
        EXPECT_EQ(compiler.generate_code(), nullptr);
    }
}

TEST(LpcCompilerTest, BytecodeGeneration) {
    // Compile a simple LPC function and generate its AST
    LpcCompiler compiler;
    EXPECT_TRUE(compiler.parse(R"(
        int f() { return 123 + 456; }
    )"));
    ASSERT_NE(compiler.get_ast(), nullptr);

    // generate the bytecode of object methods (runtime class)
    auto prog = compiler.generate_code();
    ASSERT_NE(prog, nullptr);
    lpcvm::Execution entry;
    ASSERT_TRUE(prog->lookup_method("f", &entry));
    SPDLOG_INFO("Method 'f' found in runtime class: length={}", entry.length());

    // Execute the bytecode for the method 'f' and check the data stack
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    EXPECT_EQ(entry.execute(control, stack), 1);
    ASSERT_FALSE(stack.empty());
    SPDLOG_INFO("Top of stack: variant index {}", stack.top().index());
    ASSERT_TRUE(std::holds_alternative<uint32_t>(stack.top()));
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 579);
}

TEST(LpcCompilerTest, RetainsDirectInheritanceSlotsAndModifiers) {
    auto fabric = std::make_shared<ManagedRuntime>();
    auto parent = std::make_shared<ObjectClass>(2);
    LpcObject::create(fabric, "/std/base", parent);
    LpcObject::create(fabric, "other", parent);
    std::shared_ptr<ObjectClass> program;
    {
        LpcCompiler compiler;
        compiler.use_fabric(fabric);
        ASSERT_TRUE(compiler.parse(R"(
            inherit "/std/" "base";
            int f() { return 1; }
            private inherit "/std/base" => First;
            public nomask inherit "other" => Second;
        )"));
        ASSERT_NE(compiler.get_globals()->lookup("First"), nullptr);
        ASSERT_NE(compiler.get_globals()->lookup("Second"), nullptr);
        EXPECT_EQ(std::get<uint32_t>(*compiler.get_globals()->lookup("First")->value), 1u);
        EXPECT_EQ(std::get<uint32_t>(*compiler.get_globals()->lookup("Second")->value), 2u);
        program = compiler.generate_code();
        ASSERT_NE(program, nullptr);
    }

    ASSERT_EQ(program->num_inherits(), 3u);
    const auto& first = program->get_inherit(0);
    const auto& second = program->get_inherit(1);
    const auto& third = program->get_inherit(2);
    EXPECT_TRUE(first.signature.b.is_public);
    EXPECT_FALSE(second.signature.b.is_public);
    EXPECT_TRUE(third.signature.b.is_public);
    EXPECT_TRUE(third.signature.b.is_nomask);
    for (std::size_t i = 0; i < program->num_inherits(); ++i) {
        EXPECT_EQ(program->get_inherit(i).parent, parent);
        EXPECT_EQ(program->get_inherit(i).variable_base, i * 2);
    }
    EXPECT_EQ(program->num_variables_inheriting(), 6u);
    EXPECT_NO_THROW(lpcvm::create_shared<LpcObject>(fabric, program));
}

TEST(LpcCompilerTest, RejectsContradictoryInheritanceVisibility) {
    for (const auto* source : {R"(public private inherit "base";)",
                               R"(private public inherit "base" => Base;)"}) {
        LpcCompiler compiler;
        EXPECT_FALSE(compiler.parse(source));
        ASSERT_FALSE(compiler.messages().empty());
        EXPECT_NE(compiler.messages().back().text.find("Contradictory inheritance visibility"),
                  std::string::npos);
    }
}

TEST(LpcCompilerTest, RepeatedParentsKeepIndependentState) {
    auto ancestor = std::make_shared<ObjectClass>(2);
    auto parent = std::make_shared<ObjectClass>(3);
    parent->inherit_from(ancestor);
    ObjectClass child(1);
    child.inherit_from(parent);
    child.inherit_from(parent);
    ASSERT_EQ(child.num_inherits(), 2u);
    EXPECT_EQ(child.get_inherit(0).parent, parent);
    EXPECT_EQ(child.get_inherit(1).parent, parent);
    EXPECT_EQ(child.num_variables_inheriting(), 11u);
    EXPECT_THROW(child.inherit_from(nullptr), std::invalid_argument);
}

class InheritanceTest : public ::testing::Test {
protected:
    std::shared_ptr<ManagedRuntime> fabric = std::make_shared<ManagedRuntime>();

    std::shared_ptr<ObjectClass> compile(const std::string& name, const std::string& source) {
        LpcCompiler compiler;
        compiler.use_fabric(fabric);
        compiler.set_filename(name);
        if (!compiler.parse(source)) {
            ADD_FAILURE() << "Parse failed: " << source;
            return {};
        }
        auto program = compiler.generate_code();
        EXPECT_NE(program, nullptr) << (compiler.messages().empty() ? "" : compiler.messages().back().text);
        if (program)
            LpcObject::create(fabric, name, program);
        return program;
    }

    int64_t call(std::string_view object_name, std::string_view method) {
        auto object = fabric->find_object(object_name).lock();
        if (!object)
            throw std::runtime_error("Missing test object");
        auto name = fabric->make_shared_string(method);
        lpcvm::DataStack stack;
        lpcvm::ReturnStack control;
        EXPECT_EQ((*object)->call_method(&*name, &stack, &control, 0), 1);
        EXPECT_TRUE(control.empty());
        return std::visit([](const auto& value) -> int64_t {
            if constexpr (std::is_integral_v<std::decay_t<decltype(value)>>)
                return value;
            throw std::runtime_error("Expected an integer result");
        }, stack.top());
    }
};

TEST_F(InheritanceTest, StaticAndDynamicLookupUseReverseDepthFirstPrecedence) {
    ASSERT_TRUE(compile("A", "int f() { return 2; }"));
    ASSERT_TRUE(compile("B", "int f() { return 1; }"));
    ASSERT_TRUE(compile("C", "inherit \"A\";"));
    ASSERT_TRUE(compile("D", R"(
        int unqualified() { return f(); }
        inherit "B" => Left;
        inherit "C" => Right;
        int qualified() { return Left.f() * 10 + Right.f(); }
        int dynamic() { return self->f(); }
    )"));
    EXPECT_EQ(call("D", "f"), 2);
    EXPECT_EQ(call("D", "unqualified"), 2);
    EXPECT_EQ(call("D", "qualified"), 12);
    EXPECT_EQ(call("D", "dynamic"), 2);
}

TEST_F(InheritanceTest, StaticBodiesKeepBindingsAndSelfUsesCompleteReceiver) {
    ASSERT_TRUE(compile("A", R"(
        int run() { return f(); }
        int dynamic_run() { return self->f(); }
        int f() { return 1; }
    )"));
    ASSERT_TRUE(compile("D", "inherit \"A\"; int f() { return 2; }"));
    EXPECT_EQ(call("D", "run"), 1);
    EXPECT_EQ(call("D", "dynamic_run"), 2);
    // Replacing a registration affects new generations, not existing bindings.
    ASSERT_TRUE(compile("A", "int f() { return 9; }"));
    ASSERT_TRUE(compile("E", "inherit \"A\";"));
    EXPECT_EQ(call("D", "run"), 1);
    EXPECT_EQ(call("E", "f"), 9);
}

TEST_F(InheritanceTest, PrivateEdgesAndMethodsAreLexical) {
    ASSERT_TRUE(compile("A", R"(
        private int hidden() { return 4; }
        int f() { return hidden(); }
    )"));
    auto middle = compile("B", R"(
        private inherit "A" => Parent;
        int run() { return f() + Parent.f(); }
    )");
    ASSERT_TRUE(middle);
    auto child = compile("D", "inherit \"B\"; int dynamic() { return self->run(); }");
    ASSERT_TRUE(child);
    EXPECT_EQ(call("D", "run"), 8);
    EXPECT_EQ(call("D", "dynamic"), 8);
    EXPECT_FALSE(middle->lookup_method("f", nullptr));
    EXPECT_FALSE(child->lookup_method("f", nullptr));
    EXPECT_FALSE(child->lookup_method("hidden", nullptr));
    for (const auto* source : {
        "inherit \"B\"; int bad() { return f(); }",
        "inherit \"A\" => P; int bad() { return P.hidden(); }",
        "inherit \"A\"; private int f() { return 0; }",
        "int bad() { return absent(); }"
    }) {
        LpcCompiler compiler;
        compiler.use_fabric(fabric);
        ASSERT_TRUE(compiler.parse(source));
        EXPECT_EQ(compiler.generate_code(), nullptr) << source;
    }
    ASSERT_TRUE(compile("Private", R"(
        private int hidden() { return 1; }
        int dynamic() { return self->hidden(); }
    )"));
    EXPECT_THROW(call("Private", "dynamic"), std::runtime_error);
}

TEST_F(InheritanceTest, RepeatedAndDiamondPathsKeepIndependentState) {
    ASSERT_TRUE(compile("A", R"(
        int value;
        void set(int n) { value = n; }
        int get() { return value; }
    )"));
    ASSERT_TRUE(compile("B", "int own; inherit \"A\"; int read() { return get(); }"));
    ASSERT_TRUE(compile("C", "int own; inherit \"A\";"));
    for (const auto* parents : {"inherit \"A\" => Left; inherit \"A\" => Right;",
                                "inherit \"B\" => Left; inherit \"C\" => Right;"}) {
        auto program = compile("D", std::string(parents) + R"(
            int own;
            int run() {
                own = 100;
                Left.set(10);
                Right.set(20);
                return own + Left.get() + get() + self->get();
            }
        )");
        ASSERT_TRUE(program);
        EXPECT_EQ(call("D", "run"), 150);
        if (program->num_variables_inheriting() == 5)
            EXPECT_EQ(call("D", "read"), 10);
    }
}

TEST_F(InheritanceTest, DeclarationInitializersRunForEveryDiamondPath) {
    ASSERT_TRUE(compile("A", "int value = 5; int get() { return value; }"));
    ASSERT_TRUE(compile("B", "inherit \"A\"; int read() { return get(); }"));
    ASSERT_TRUE(compile("C", "inherit \"A\"; int read() { return get(); }"));
    auto child = compile("D", R"(
        inherit "B" => Left;
        inherit "C" => Right;
        int sum = Left.read() + Right.read();
        int total() { return sum; }
    )");
    ASSERT_TRUE(child);
    EXPECT_EQ(call("D", "total"), 10);
    EXPECT_EQ(call("D", "get"), 5);
}

TEST_F(InheritanceTest, PrivateParentCreateIsNotReusedByChild) {
    ASSERT_TRUE(compile("Parent", "private void create() {}"));
    auto child = compile("Child", "inherit \"Parent\"; int value = 2;");
    ASSERT_TRUE(child);
    EXPECT_TRUE(child->lookup_method("create", nullptr));
}

TEST(LpcCompilerTest, ImplicitCreateHandlesForwardDeclarationsAndNameConflicts) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(R"(
        int create(int n);
        int value = 4;
        int invoke() { create(9); return value; }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto object = lpcvm::create_shared<LpcObject>(runtime, program);
    auto name = runtime->make_shared_string("invoke");
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ(object->call_method(&*name, &stack, &control, 0), 1);
    EXPECT_EQ(std::get<uint32_t>(stack.pop()), 4u);

    LpcCompiler conflict;
    ASSERT_TRUE(conflict.parse("int create; int value = 1;"));
    EXPECT_EQ(conflict.generate_code(), nullptr);
    ASSERT_FALSE(conflict.messages().empty());
    EXPECT_NE(conflict.messages().back().text.find("conflicts with implicit create"), std::string::npos);

    LpcCompiler private_create;
    ASSERT_TRUE(private_create.parse("int value = 1; private void create() {}"));
    auto private_program = private_create.generate_code();
    ASSERT_NE(private_program, nullptr);
    EXPECT_FALSE(private_program->lookup_method("create", nullptr));
    EXPECT_TRUE(private_program->lookup_method("create", nullptr, true));

    LpcCompiler private_forward;
    ASSERT_TRUE(private_forward.parse("private void create(); int value = 1;"));
    auto forward_program = private_forward.generate_code();
    ASSERT_NE(forward_program, nullptr);
    EXPECT_FALSE(forward_program->lookup_method("create", nullptr));
    EXPECT_TRUE(forward_program->lookup_method("create", nullptr, true));
}

TEST_F(InheritanceTest, StaticBindingsSharePathsButKeepDistinctDiamondBranches) {
    auto ancestor = compile("A", "int f() { return 1; } int g() { return 2; }");
    ASSERT_TRUE(ancestor);
    ASSERT_TRUE(compile("B", "inherit \"A\";"));
    ASSERT_TRUE(compile("C", "inherit \"A\";"));
    auto program = compile("D", R"(
        inherit "B" => Left;
        inherit "C" => Right;
        int left() { return Left.f() + Left.g(); }
        int right() { return Right.f(); }
    )");
    ASSERT_TRUE(program);
    ASSERT_EQ(program->num_inherits(), 2u);
    const auto left = program->get_method(2).inheriting;
    const auto left_again = program->get_method(3).inheriting;
    const auto right = program->get_method(4).inheriting;
    ASSERT_GE(left, 0);
    ASSERT_GE(right, 0);
    EXPECT_EQ(left, left_again);
    EXPECT_NE(left, right);
    EXPECT_EQ(program->get_inheritance_path(left).parent, ancestor);
    EXPECT_EQ(program->get_inheritance_path(right).parent, ancestor);
    EXPECT_EQ(program->get_inheritance_path(left).variable_base, 0);
    EXPECT_EQ(program->get_inheritance_path(right).variable_base, 0);
    EXPECT_EQ(call("D", "left"), 3);
    EXPECT_EQ(call("D", "right"), 1);
    auto top = compile("Top", "inherit \"D\" => Parent; int deep() { return Parent.f(); }");
    ASSERT_TRUE(top);
    const auto deep = top->get_method(1).inheriting;
    ASSERT_GE(deep, 0);
    EXPECT_EQ(top->get_inheritance_path(deep).parent, ancestor);
    EXPECT_EQ(call("Top", "deep"), 1);
}

TEST_F(InheritanceTest, PathBindingsSurviveCopiesAndLaterDirectInheritance) {
    auto ancestor = compile("A", R"(
        public status enabled = 1;
        int f() { return enabled; }
        int g() { return enabled + 1; }
    )");
    ASSERT_TRUE(ancestor);
    auto middle = compile("B", "int padding; inherit \"A\";");
    ASSERT_TRUE(middle);
    auto program = compile("D", R"(
        public status own = 1;
        inherit "B" => Parent;
        int bound() { return Parent.f() + Parent.g(); }
        int dynamic() { return self->f(); }
    )");
    ASSERT_TRUE(program);
    ASSERT_EQ(program->num_inherits(), 1u);
    const auto path = program->get_method(3).inheriting;
    ASSERT_GE(path, 0);
    EXPECT_EQ(program->get_method(4).inheriting, path);
    EXPECT_EQ(program->get_inheritance_path(path).parent, ancestor);
    EXPECT_EQ(program->get_inheritance_path(path).variable_base, 2);
    EXPECT_EQ(call("D", "bound"), 3);

    auto copy = std::make_shared<ObjectClass>(*program);
    auto added = compile("X", "int f() { return 9; }");
    ASSERT_TRUE(added);
    EXPECT_THROW(program->inherit_from(added), std::runtime_error);
    copy->inherit_from(added);
    ASSERT_EQ(copy->num_inherits(), 2u);
    EXPECT_EQ(program->get_inherit(0).parent, middle);
    EXPECT_EQ(copy->get_inherit(1).parent, added);
    EXPECT_EQ(copy->num_variables_inheriting(), 3u);
    EXPECT_EQ(copy->lookup_status("enabled"), 2u);
    ObjectClass::ResolvedMethod selected;
    ASSERT_TRUE(copy->resolve_method("f", selected, true, 1));
    EXPECT_EQ(selected.program, added.get());
    EXPECT_THROW(added->inherit_from(program), std::runtime_error);
    EXPECT_EQ(call("D", "bound"), 3);
    EXPECT_EQ(call("D", "dynamic"), 1);

    ASSERT_EQ(copy->num_inherits(), 2u);
    LpcObject::create(fabric, "Copy", copy);
    EXPECT_EQ(copy->state_layout().num_statuses, 2u);
    EXPECT_EQ(call("Copy", "bound"), 3);
    EXPECT_EQ(call("Copy", "dynamic"), 9);
    EXPECT_THROW(middle->inherit_from(added), std::runtime_error);
    EXPECT_EQ(call("Copy", "bound"), 3);
    EXPECT_EQ(call("Copy", "dynamic"), 9);
}

TEST_F(InheritanceTest, RetainedPathsPreventOwnershipCyclesAfterAncestorReplacement) {
    auto ancestor = compile("A", "int f() { return 4; }");
    auto middle = compile("B", "inherit \"A\";");
    auto child = compile("D", "inherit \"B\"; int run() { return f(); }");
    ASSERT_TRUE(ancestor && middle && child);

    EXPECT_THROW(*middle = ObjectClass(), std::runtime_error);
    EXPECT_EQ(call("D", "run"), 4);
    EXPECT_THROW(ancestor->inherit_from(child), std::runtime_error);
}

TEST_F(InheritanceTest, UsingAliasesSelectStateAndRestoreNestedContexts) {
    ASSERT_TRUE(compile("A", R"(
        int value;
        void set(int n) { value = n; }
        int get() { return value; }
        int sum(int a, int b) { return a + b; }
        int options(int first, ...rest) { return first + rest[1] + rest["extra"]; }
    )"));
    ASSERT_TRUE(compile("B", "int own; inherit \"A\";"));
    ASSERT_TRUE(compile("D", R"(
        private inherit "B" => Left;
        inherit "B" => Right;
        int get() { return 100; }
        int helper() { return get(); }
        int run() {
            int result;
            using (Left) {
                .set(10);
                using (Right) { .set(20); result = .get(); }
                result += .sum(.get(), Right.get());
                result += .options(1, 2, extra = 3);
                result += helper();
            }
            using (Right) return result + .get();
        }
    )"));
    EXPECT_EQ(call("D", "run"), 176);
    ASSERT_TRUE(compile("E", "inherit \"D\";"));
    EXPECT_EQ(call("E", "run"), 176);
}

TEST_F(InheritanceTest, UsingDoesNotFallBackOrExposePrivateMethods) {
    ASSERT_TRUE(compile("A", "private int hidden() { return 1; }"));
    for (const auto* method : {"hidden", "missing"}) {
        LpcCompiler compiler;
        compiler.use_fabric(fabric);
        ASSERT_TRUE(compiler.parse(std::string(R"(
            inherit "A" => Parent;
            int missing() { return 2; }
            int run() { using (Parent) return .)") + method + "(); }"));
        EXPECT_EQ(compiler.generate_code(), nullptr);
        ASSERT_FALSE(compiler.messages().empty());
        EXPECT_NE(compiler.messages().back().text.find(std::string("Parent.") + method),
                  std::string::npos);
    }
}

TEST_F(InheritanceTest, ContextCallSyntaxMustMatchInnermostUsingAlias) {
    ASSERT_TRUE(compile("A", "int value() { return 1; }"));
    for (const auto* body : {
        "return .value();",
        "using (Parent) return ::value();",
        "using (Parent) { } return .value();",
        "mount (\"module\" => Module); using (Module) return .value();",
        "mount (\"module\" => Module); using (Parent) using (Module) return .value();"
    }) {
        SCOPED_TRACE(body);
        LpcCompiler compiler;
        compiler.use_fabric(fabric);
        ASSERT_TRUE(compiler.parse(std::string(R"(inherit "A" => Parent; int run() { )") + body + " }"));
        EXPECT_EQ(compiler.generate_code(), nullptr);
        ASSERT_FALSE(compiler.messages().empty());
        EXPECT_NE(compiler.messages().back().text.find("using context"), std::string::npos);
    }
}

TEST_F(InheritanceTest, RejectsCyclesAndStateOffsetOverflow) {
    auto a = std::make_shared<ObjectClass>();
    auto b = std::make_shared<ObjectClass>();
    b->inherit_from(a);
    EXPECT_THROW(a->inherit_from(b), std::runtime_error);
    EXPECT_THROW(a->inherit_from(a), std::runtime_error);
    EXPECT_EQ(a->num_inherits(), 0u);
    auto huge = std::make_shared<ObjectClass>(static_cast<std::size_t>(INT32_MAX));
    ObjectClass child(1);
    EXPECT_THROW(child.inherit_from(huge), std::length_error);
    EXPECT_EQ(child.num_inherits(), 0u);
}

TEST_F(InheritanceTest, InaccessibleCandidatesDoNotHideEarlierPublicParents) {
    ASSERT_TRUE(compile("A", "int f() { return 1; }"));
    ASSERT_TRUE(compile("B", "private int f() { return 9; }"));
    ASSERT_TRUE(compile("C", "private inherit \"A\";"));
    for (const auto* last : {"B", "C"}) {
        ASSERT_TRUE(compile("D", std::string("inherit \"A\"; inherit \"") + last + R"(";
            int run() { return f() + self->f(); }
        )"));
        EXPECT_EQ(call("D", "run"), 2);
    }
}

TEST_F(InheritanceTest, PolicySelectsRetainedBlueprintBeforeLookup) {
    struct PolicyRuntime : ManagedRuntime {
        std::string selected = "actual";
        std::shared_ptr<ObjectClass> resolve_inheritance(std::string_view requested) override {
            return ManagedRuntime::resolve_inheritance(requested == "requested" ? selected : requested);
        }
    };
    auto policy = std::make_shared<PolicyRuntime>();
    fabric = policy;
    auto actual = compile("actual", "int state; int f() { return 7; }");
    ASSERT_TRUE(actual);
    auto child = compile("D", R"(
        inherit "requested" => First;
        inherit "requested" => Second;
        int run() { return First.f() + f() + self->f(); }
    )");
    ASSERT_TRUE(child);
    EXPECT_EQ(child->get_inherit(0).parent, actual);
    EXPECT_EQ(child->get_inherit(1).parent, actual);
    EXPECT_EQ(child->num_variables_inheriting(), 2u);
    policy->selected = "replacement";
    ASSERT_TRUE(compile("replacement", "int f() { return 9; }"));
    ASSERT_TRUE(compile("E", "inherit \"requested\";"));
    EXPECT_EQ(call("D", "run"), 21);
    EXPECT_EQ(call("E", "f"), 9);
}

TEST_F(InheritanceTest, InvalidDeclarationsAndBindingsFailExplicitly) {
    for (const auto* source : {
        "inherit \"missing\";",
        "string path; inherit path => P;",
        "int f() { return missing(); }",
        "int f() { return .g(); }"
    }) {
        LpcCompiler compiler;
        compiler.use_fabric(fabric);
        ASSERT_TRUE(compiler.parse(source));
        EXPECT_EQ(compiler.generate_code(), nullptr) << source;
        EXPECT_FALSE(compiler.messages().empty());
    }
    LpcCompiler compiler;
    EXPECT_FALSE(compiler.parse("private public int f() { return 1; }"));
    EXPECT_FALSE(compiler.parse("int f() { return P.missing(); }"));
}

TEST(LpcCompilerTest, MappingAggregation) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(R"(
        mapping f() {
            return ([ "left": 1 + 2, "right": 4, "left": 5 ]);
        }
        mapping empty() { return ([]); }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);

    for (const auto* method : {"f", "empty"}) {
        SCOPED_TRACE(method);
        lpcvm::Execution entry(runtime);
        ASSERT_TRUE(program->lookup_method(method, &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        ASSERT_EQ(entry.execute(control, stack), 1);
        ASSERT_TRUE(std::holds_alternative<LpcMappingRef>(stack.top()));
        const auto& mapping = std::get<LpcMappingRef>(stack.top());
        ASSERT_TRUE(mapping);
        if (std::string_view(method) == "f") {
            EXPECT_EQ(mapping->size(), 2u);
            const auto* left = mapping->find({runtime->make_shared_string("left")});
            const auto* right = mapping->find({runtime->make_shared_string("right")});
            ASSERT_NE(left, nullptr);
            ASSERT_NE(right, nullptr);
            EXPECT_EQ(std::get<uint32_t>(left->value), 5u);
            EXPECT_EQ(std::get<uint32_t>(right->value), 4u);
        } else {
            EXPECT_EQ(mapping->size(), 0u);
        }
    }
}

TEST(LpcCompilerTest, TwoTargetComprehensions) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(R"(
        mixed from_mapping() {
            int key; int value; int calls = 0;
            mixed list = ({key + value foreach key, value in
                (calls++, ([1: 10, 2: 20])) if key == 2});
            mapping inverse = ([value: key foreach key, value in ([1: 10, 2: 20])]);
            return ({list, inverse, calls});
        }
        mixed from_array() {
            int key = 7; int value = 8;
            mixed list = ({key * 10 + value foreach key, value in ({4, 5, 6}) if key != 1});
            mapping inverse = ([value: key foreach key, value in ({4, 5, 4})]);
            return ({list, inverse, key, value});
        }
        mixed empty() {
            int key = 7; int value = 8;
            mixed list = ({key + value foreach key, value in ({})});
            mapping result = ([key: value foreach key, value in ([])]);
            return ({list, result, key, value});
        }
        mixed skipped_final() {
            int key = 7; int value = 8;
            mixed list = ({value foreach key, value in ({5, 6}) if key == 0});
            return ({list, key, value});
        }
        mixed alias() {
            int x;
            mixed list = ({x foreach x, x in ({3, 4})});
            mapping result = ([x: x foreach x, x in ([1: 3, 2: 4])]);
            return ({list, result});
        }
        mapping nested() {
            int i; int value; int j; int inner;
            return ([i: ({j + inner foreach j, inner in ({value})})
                foreach i, value in ({1, 2})]);
        }
        mapping changing_source() {
            int key; int value; mapping source = ([1: 1, 2: 2]);
            return ([key: value foreach key, value in source
                if (key == 1 ? (source[3] = 3, 1) : 1)]);
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    const auto run = [&](const char* method) -> SValue {
        lpcvm::Execution entry(runtime);
        EXPECT_TRUE(program->lookup_method(method, &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(int32_t{77});
        EXPECT_EQ(entry.execute(control, stack), 1);
        EXPECT_EQ(stack.size(), 2u);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 77);
        EXPECT_TRUE(control.empty());
        return stack.pop();
    };
    const auto mapped = std::get<LpcArrayRef>(run("from_mapping"));
    const auto mapped_list = std::get<LpcArrayRef>((*mapped)[0].value);
    ASSERT_EQ(mapped_list->size(), 1u);
    EXPECT_EQ(numeric_value((*mapped_list)[0].value), 22);
    const auto inverse = std::get<LpcMappingRef>((*mapped)[1].value);
    const auto* ten = inverse->find({uint32_t{10}});
    const auto* twenty = inverse->find({uint32_t{20}});
    ASSERT_NE(ten, nullptr);
    ASSERT_NE(twenty, nullptr);
    EXPECT_EQ(numeric_value(ten->value), 1);
    EXPECT_EQ(numeric_value(twenty->value), 2);
    EXPECT_EQ(numeric_value((*mapped)[2].value), 1);

    const auto array = std::get<LpcArrayRef>(run("from_array"));
    const auto list = std::get<LpcArrayRef>((*array)[0].value);
    ASSERT_EQ(list->size(), 2u);
    EXPECT_EQ(numeric_value((*list)[0].value), 4);
    EXPECT_EQ(numeric_value((*list)[1].value), 26);
    const auto by_value = std::get<LpcMappingRef>((*array)[1].value);
    const auto* four = by_value->find({uint32_t{4}});
    const auto* five = by_value->find({uint32_t{5}});
    ASSERT_NE(four, nullptr);
    ASSERT_NE(five, nullptr);
    EXPECT_EQ(numeric_value(four->value), 2);
    EXPECT_EQ(numeric_value(five->value), 1);
    EXPECT_EQ(numeric_value((*array)[2].value), 2);
    EXPECT_EQ(numeric_value((*array)[3].value), 4);

    const auto empty = std::get<LpcArrayRef>(run("empty"));
    EXPECT_EQ(std::get<LpcArrayRef>((*empty)[0].value)->size(), 0u);
    EXPECT_EQ(std::get<LpcMappingRef>((*empty)[1].value)->size(), 0u);
    EXPECT_EQ(numeric_value((*empty)[2].value), 7);
    EXPECT_EQ(numeric_value((*empty)[3].value), 8);
    const auto skipped = std::get<LpcArrayRef>(run("skipped_final"));
    EXPECT_EQ(std::get<LpcArrayRef>((*skipped)[0].value)->size(), 1u);
    EXPECT_EQ(numeric_value((*skipped)[1].value), 1);
    EXPECT_EQ(numeric_value((*skipped)[2].value), 6);
    const auto alias = std::get<LpcArrayRef>(run("alias"));
    const auto alias_list = std::get<LpcArrayRef>((*alias)[0].value);
    ASSERT_EQ(alias_list->size(), 2u);
    EXPECT_EQ(numeric_value((*alias_list)[0].value), 3);
    EXPECT_EQ(numeric_value((*alias_list)[1].value), 4);
    const auto alias_map = std::get<LpcMappingRef>((*alias)[1].value);
    const auto* three = alias_map->find({uint32_t{3}});
    const auto* alias_four = alias_map->find({uint32_t{4}});
    ASSERT_NE(three, nullptr);
    ASSERT_NE(alias_four, nullptr);
    EXPECT_EQ(numeric_value(three->value), 3);
    EXPECT_EQ(numeric_value(alias_four->value), 4);
    const auto nested = std::get<LpcMappingRef>(run("nested"));
    const auto* row = nested->find({uint32_t{1}});
    ASSERT_NE(row, nullptr);
    const auto nested_list = std::get<LpcArrayRef>(row->value);
    ASSERT_EQ(nested_list->size(), 1u);
    EXPECT_EQ(numeric_value((*nested_list)[0].value), 2);
    const auto changing = std::get<LpcMappingRef>(run("changing_source"));
    EXPECT_EQ(changing->size(), 3u);
    EXPECT_NE(changing->find({uint32_t{3}}), nullptr);
}

TEST(LpcCompilerTest, TwoTargetComprehensionStringsAndInvalidObjectSources) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(R"(
        mapping strings() {
            string key; string value;
            return ([key: (value += "!") foreach key, value in (["a": "x", "b": "y"])]);
        }
        mixed invalid(object room) {
            int key = 7; int value = 8;
            mixed a = catch (({key + value foreach key, value in room}));
            mixed b = catch (([key: value foreach key, value in room]));
            return ({a, b, key, value});
        }
    )"));
    for (int mode : {0, 1, 2, 3}) {
        SCOPED_TRACE(mode);
        lpcvm::CodeGenerationOptions options;
        options.use_local_string_buffer = (mode & 1) != 0;
        options.use_string_accumulator = (mode & 2) != 0;
        auto program = compiler.generate_code(options);
        ASSERT_NE(program, nullptr);
        lpcvm::Execution entry(runtime);
        ASSERT_TRUE(program->lookup_method("strings", &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        ASSERT_EQ(entry.execute(control, stack), 1);
        const auto mapping = std::get<LpcMappingRef>(stack.top());
        const auto* a = mapping->find({runtime->make_shared_string("a")});
        const auto* b = mapping->find({runtime->make_shared_string("b")});
        ASSERT_NE(a, nullptr);
        ASSERT_NE(b, nullptr);
        EXPECT_EQ(std::get<LpcStringRef>(a->value)->view(), "x!");
        EXPECT_EQ(std::get<LpcStringRef>(b->value)->view(), "y!");

        auto room = lpcvm::create_shared<LpcObject>(runtime, nullptr);
        lpcvm::ObjectHandle expired;
        {
            auto temporary = lpcvm::create_shared<LpcObject>(runtime, nullptr);
            expired = lpcvm::ObjectHandle(temporary);
        }
        ASSERT_TRUE(program->lookup_method("invalid", &entry));
        for (const lpcvm::ObjectHandle& handle : {lpcvm::ObjectHandle(room), expired}) {
            lpcvm::ReturnStack control2;
            lpcvm::DataStack stack2;
            stack2.push(handle);
            ASSERT_EQ(entry.execute(control2, stack2, 1), 1);
            const auto result = std::get<LpcArrayRef>(stack2.top());
            EXPECT_TRUE(std::holds_alternative<LpcMappingRef>((*result)[0].value));
            EXPECT_TRUE(std::holds_alternative<LpcMappingRef>((*result)[1].value));
            EXPECT_EQ(numeric_value((*result)[2].value), 7);
            EXPECT_EQ(numeric_value((*result)[3].value), 8);
        }
    }
}

TEST(LpcCompilerTest, TwoTargetComprehensionsRequireVariables) {
    for (const auto* source : {
        "mixed f(mixed a) { int x; return ({x foreach x, missing in a}); }",
        "mixed f(mixed a) { int x; return ([x: x foreach missing, x in a]); }",
        "mixed f(mixed a) { int x; return ({x foreach int x, x in a}); }",
        "mixed f(mixed a) { int x; return ([x: x foreach x, f in a]); }",
        "mixed f(mixed a) { int x; return ({x foreach x, x, x in a}); }",
    }) {
        SCOPED_TRACE(source);
        LpcCompiler compiler;
        EXPECT_FALSE(compiler.parse(source));
    }
}

TEST(LpcCompilerTest, MappingComprehensionEvaluationAndSources) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(R"(
        mixed ordered() {
            int x = 9; int order = 0;
            mapping result = ([ (order = order * 10 + 2, x % 2):
                (order = order * 10 + 3, x * 10)
                foreach x in (order = 1, ({1, 2, 3}))
                if (order = order * 10 + 4, x != 2) ]);
            return ({result, x, order});
        }
        mixed empty() {
            int x = 9;
            return ({([x: x foreach x in ({})]), x});
        }
        mapping nested() {
            int x; int y;
            return ([ (catch { int a = 0; }, x):
                ([ (catch { int b = 0; }, y): x + y foreach y in ({3, 4}) ])
                foreach x in ({1, 2}) ]);
        }
        mapping from_mapping() {
            int value;
            return ([value: value * 2 foreach value in ([1: 2, 3: 4])]);
        }
        mapping changing_source() {
            int value; mapping source = ([1: 1, 2: 2]);
            return ([value: value foreach value in source
                if (value == 1 ? (source[3] = 3, 1) : 1)]);
        }
        mapping ternary() {
            int x;
            return ([x ? x : 5: x ? 7 : 9 foreach x in ({0, 1})]);
        }
        mapping from_object(object room) {
            object item;
            return ([item: item foreach item in room]);
        }
        mixed failure() {
            int x = 5; int count = 0;
            mixed error = catch (([10 / (x - 2): count++ foreach x in ({1, 2, 3})]));
            return ({error, x, count});
        }
        mapping rejected() {
            int x;
            return ([10 / 0: 10 / 0 foreach x in ({1, 2}) if 0]);
        }
        mixed invalid_source() {
            int x;
            return catch (([x: x foreach x in 123]));
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    const auto run = [&](const char* method, std::initializer_list<SValue> args = {}) -> SValue {
        lpcvm::Execution entry(runtime);
        EXPECT_TRUE(program->lookup_method(method, &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(int32_t{77});
        for (const auto& arg : args)
            stack.push(arg);
        EXPECT_EQ(entry.execute(control, stack, args.size()), 1);
        EXPECT_EQ(stack.size(), 2u);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 77);
        EXPECT_TRUE(control.empty());
        return stack.pop();
    };
    const auto ordered = std::get<LpcArrayRef>(run("ordered"));
    const auto result = std::get<LpcMappingRef>((*ordered)[0].value);
    ASSERT_EQ(result->size(), 1u);
    const auto* duplicate = result->find({uint32_t{1}});
    ASSERT_NE(duplicate, nullptr);
    EXPECT_EQ(numeric_value(duplicate->value), 30);
    EXPECT_EQ(numeric_value((*ordered)[1].value), 3);
    EXPECT_EQ(numeric_value((*ordered)[2].value), 14234423);
    const auto empty = std::get<LpcArrayRef>(run("empty"));
    EXPECT_EQ(std::get<LpcMappingRef>((*empty)[0].value)->size(), 0u);
    EXPECT_EQ(numeric_value((*empty)[1].value), 9);
    EXPECT_EQ(std::get<LpcMappingRef>(run("rejected"))->size(), 0u);

    const auto outer = std::get<LpcMappingRef>(run("nested"));
    ASSERT_EQ(outer->size(), 2u);
    const auto* row = outer->find({uint32_t{2}});
    ASSERT_NE(row, nullptr);
    const auto inner = std::get<LpcMappingRef>(row->value);
    ASSERT_EQ(inner->size(), 2u);
    const auto* entry = inner->find({uint32_t{4}});
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(numeric_value(entry->value), 6);
    const auto mapped = std::get<LpcMappingRef>(run("from_mapping"));
    ASSERT_EQ(mapped->size(), 2u);
    const auto* first = mapped->find({uint32_t{2}});
    const auto* second = mapped->find({uint32_t{4}});
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(numeric_value(first->value), 4);
    EXPECT_EQ(numeric_value(second->value), 8);
    const auto changing = std::get<LpcMappingRef>(run("changing_source"));
    ASSERT_EQ(changing->size(), 3u);
    EXPECT_NE(changing->find({uint32_t{3}}), nullptr);
    const auto ternary = std::get<LpcMappingRef>(run("ternary"));
    const auto* zero = ternary->find({uint32_t{5}});
    const auto* one = ternary->find({uint32_t{1}});
    ASSERT_NE(zero, nullptr);
    ASSERT_NE(one, nullptr);
    EXPECT_EQ(numeric_value(zero->value), 9);
    EXPECT_EQ(numeric_value(one->value), 7);

    auto room = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    auto child = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    auto grandchild = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    const lpcvm::ObjectHandle hr(room), hc(child), hg(grandchild);
    ASSERT_TRUE(move_object(hc, hr));
    ASSERT_TRUE(move_object(hg, hc));
    const auto inventory = std::get<LpcMappingRef>(run("from_object", {hr}));
    ASSERT_EQ(inventory->size(), 1u);
    const auto* object_entry = inventory->find({hc});
    ASSERT_NE(object_entry, nullptr);
    EXPECT_EQ(std::get<lpcvm::ObjectHandle>(object_entry->value), hc);
    const auto failure = std::get<LpcArrayRef>(run("failure"));
    EXPECT_TRUE(std::holds_alternative<LpcMappingRef>((*failure)[0].value));
    EXPECT_EQ(numeric_value((*failure)[1].value), 2);
    EXPECT_EQ(numeric_value((*failure)[2].value), 1);
    EXPECT_TRUE(std::holds_alternative<LpcMappingRef>(run("invalid_source")));
}

TEST(LpcCompilerTest, MappingComprehensionOwnsStringKeysAndValues) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(R"(
        mapping f() {
            string item;
            return ([item: (item += "!") foreach item in ({"a", "b"})]);
        }
    )"));
    for (int mode : {0, 1, 2, 3}) {
        SCOPED_TRACE(mode);
        lpcvm::CodeGenerationOptions options;
        options.use_local_string_buffer = (mode & 1) != 0;
        options.use_string_accumulator = (mode & 2) != 0;
        auto program = compiler.generate_code(options);
        ASSERT_NE(program, nullptr);
        lpcvm::Execution entry(runtime);
        ASSERT_TRUE(program->lookup_method("f", &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        ASSERT_EQ(entry.execute(control, stack), 1);
        const auto mapping = std::get<LpcMappingRef>(stack.top());
        ASSERT_EQ(mapping->size(), 2u);
        const auto* a = mapping->find({runtime->make_shared_string("a")});
        const auto* b = mapping->find({runtime->make_shared_string("b")});
        ASSERT_NE(a, nullptr);
        ASSERT_NE(b, nullptr);
        EXPECT_EQ(std::get<LpcStringRef>(a->value)->view(), "a!");
        EXPECT_EQ(std::get<LpcStringRef>(b->value)->view(), "b!");
    }
}

TEST(LpcCompilerTest, MappingComprehensionRequiresExistingVariable) {
    for (const auto* source : {
        "mapping f(mixed a) { return ([ x: x foreach x in a ]); }",
        "mapping f(mixed a) { int x; return ([ x: x foreach int x in a ]); }",
        "mapping f(mixed a) { return ([ 1: 2 foreach f in a ]); }",
    }) {
        SCOPED_TRACE(source);
        LpcCompiler compiler;
        EXPECT_FALSE(compiler.parse(source));
    }
}

TEST(LpcCompilerTest, ArrayComprehensionEvaluationAndNestedScopes) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(R"(
        mixed f() {
            int x = 9; int calls = 0;
            mixed items = ({10, 20, 30});
            mixed result = ({ (calls++, x + 1) foreach x in (calls++, items) if x != 20 });
            return ({result[0], result[1], x, calls});
        }
        mixed empty() {
            int x = 9;
            mixed result = ({ x foreach x in ({}) });
            return ({result, x});
        }
        mixed filtered() {
            int x = 9;
            mixed result = ({ x foreach x in ({1, 2}) if 0 });
            return ({result, x});
        }
        mixed nested() {
            int x; int y;
            return ({ 7, ({ ({ (catch { int tmp = x; }, x + y)
                foreach y in ({3, 4}) }) foreach x in ({1, 2}) }), 8 });
        }
        mixed failure() {
            int x;
            return ({7, catch (({ x foreach x in 123 })), 9});
        }
        mixed projection_failure() {
            int x;
            return ({catch (({ 10 / (x - 2) foreach x in ({1, 2, 3}) })), x});
        }
        mixed same_target() {
            mixed x = ({1, 2});
            mixed result = ({x foreach x in x});
            return ({result, x});
        }
        int mapping_values() {
            int x;
            mixed result = ({x + 1 foreach x in ([1: 2, 3: 4])});
            return result[0] + result[1];
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    const auto run = [&](const char* method) {
        lpcvm::Execution entry(runtime);
        EXPECT_TRUE(program->lookup_method(method, &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(int32_t{77});
        EXPECT_EQ(entry.execute(control, stack), 1);
        EXPECT_EQ(stack.size(), 2u);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 77);
        EXPECT_TRUE(control.empty());
        return std::get<LpcArrayRef>(stack.top());
    };
    const auto number = [](const lpcvm::svalue_t& item) -> int64_t {
        return std::visit([](const auto& value) -> int64_t {
            if constexpr (std::is_integral_v<std::decay_t<decltype(value)>>)
                return static_cast<int64_t>(value);
            return -1;
        }, item.value);
    };
    const auto result = run("f");
    ASSERT_EQ(result->size(), 4u);
    EXPECT_EQ(number((*result)[0]), 11);
    EXPECT_EQ(number((*result)[1]), 31);
    EXPECT_EQ(number((*result)[2]), 30);
    EXPECT_EQ(number((*result)[3]), 3);
    const auto empty = run("empty");
    ASSERT_EQ(empty->size(), 2u);
    EXPECT_EQ(std::get<LpcArrayRef>((*empty)[0].value)->size(), 0u);
    EXPECT_EQ(number((*empty)[1]), 9);
    const auto filtered = run("filtered");
    EXPECT_EQ(std::get<LpcArrayRef>((*filtered)[0].value)->size(), 0u);
    EXPECT_EQ(number((*filtered)[1]), 2);
    const auto nested = run("nested");
    ASSERT_EQ(nested->size(), 3u);
    EXPECT_EQ(number((*nested)[0]), 7);
    EXPECT_EQ(number((*nested)[2]), 8);
    const auto rows = std::get<LpcArrayRef>((*nested)[1].value);
    ASSERT_EQ(rows->size(), 2u);
    const auto first = std::get<LpcArrayRef>((*rows)[0].value);
    const auto second = std::get<LpcArrayRef>((*rows)[1].value);
    ASSERT_EQ(first->size(), 2u);
    ASSERT_EQ(second->size(), 2u);
    EXPECT_EQ(number((*first)[0]), 4);
    EXPECT_EQ(number((*first)[1]), 5);
    EXPECT_EQ(number((*second)[0]), 5);
    EXPECT_EQ(number((*second)[1]), 6);
    const auto failure = run("failure");
    ASSERT_EQ(failure->size(), 3u);
    EXPECT_EQ(number((*failure)[0]), 7);
    EXPECT_TRUE(std::holds_alternative<LpcMappingRef>((*failure)[1].value));
    EXPECT_EQ(number((*failure)[2]), 9);
    const auto projection_failure = run("projection_failure");
    ASSERT_EQ(projection_failure->size(), 2u);
    EXPECT_TRUE(std::holds_alternative<LpcMappingRef>((*projection_failure)[0].value));
    EXPECT_EQ(number((*projection_failure)[1]), 2);
    const auto same_target = run("same_target");
    const auto values = std::get<LpcArrayRef>((*same_target)[0].value);
    ASSERT_EQ(values->size(), 2u);
    EXPECT_EQ(number((*values)[0]), 1);
    EXPECT_EQ(number((*values)[1]), 2);
    EXPECT_EQ(number((*same_target)[1]), 2);
    lpcvm::Execution mapping_entry(runtime);
    ASSERT_TRUE(program->lookup_method("mapping_values", &mapping_entry));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    ASSERT_EQ(mapping_entry.execute(control, stack), 1);
    EXPECT_EQ(number({stack.top()}), 8);
}

TEST(LpcCompilerTest, ArrayComprehensionStringsAndGrowth) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(R"(
        mixed f(mixed items) {
            string s;
            return ({ s + "!" foreach s in items });
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto items = runtime->make_container<LpcArrayRef>(100);
    for (std::size_t i = 0; i < items->size(); ++i)
        (*items)[i].value = runtime->make_shared_string(i % 2 ? "b" : "a");
    lpcvm::Execution entry(runtime);
    ASSERT_TRUE(program->lookup_method("f", &entry));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(items);
    ASSERT_EQ(entry.execute(control, stack, 1), 1);
    const auto result = std::get<LpcArrayRef>(stack.top());
    ASSERT_EQ(result->size(), 100u);
    for (std::size_t i = 0; i < result->size(); ++i)
        EXPECT_EQ(std::get<LpcStringRef>((*result)[i].value)->view(), i % 2 ? "b!" : "a!");
}

TEST(LpcCompilerTest, ArrayComprehensionRequiresExistingVariable) {
    for (const auto* source : {
        "mixed f(mixed a) { return ({ x foreach x in a }); }",
        "mixed f(mixed a) { int x; return ({ x foreach int x in a }); }",
        "mixed f(mixed a) { return ({ 1 foreach f in a }); }",
    }) {
        SCOPED_TRACE(source);
        LpcCompiler compiler;
        EXPECT_FALSE(compiler.parse(source));
    }
}

TEST(LpcCompilerTest, ReturnsTemporaryStringArgument) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        string identity(string value) { return value; }
        string forward(string value) { return identity(value); }
    )"));
    auto prog = compiler.generate_code();
    ASSERT_NE(prog, nullptr);

    for (const auto* method : {"identity", "forward"}) {
        SCOPED_TRACE(method);
        lpcvm::Execution entry;
        ASSERT_TRUE(prog->lookup_method(method, &entry));
        for (const auto& text : {std::string(), std::string("hello\0world", 11), std::string(128, 'x')}) {
            SCOPED_TRACE(text.size());
            lpcvm::ReturnStack control;
            lpcvm::DataStack stack;
            stack.push_temp_string("caller");
            stack.push_temp_string(text);
            ASSERT_EQ(entry.execute(control, stack, 1), 1);
            ASSERT_EQ(stack.size(), 2u);
            ASSERT_TRUE(std::holds_alternative<TemporaryString>(stack.top()));
            EXPECT_EQ(stack.fetch_temp_string(0), "caller");
            EXPECT_EQ(stack.fetch_temp_string(1), text);
            EXPECT_TRUE(control.empty());
            EXPECT_TRUE(std::holds_alternative<std::monostate>(stack.pop()));
            EXPECT_EQ(stack.fetch_temp_string(0), "caller");
        }
    }
}

TEST(LpcCompilerTest, StringConcatenationAndCompoundAssignment) {
    struct TestCase {
        const char* source;
        std::string expected;
    };
    for (const auto& test : {
        TestCase{R"(string f() { return "a" + "" + "b"; })", "ab"},
        TestCase{R"(string f() { string s = "A"; s += "B"; s += "C"; return s; })", "ABC"},
        TestCase{R"(string f() { string s = "A"; string t = s; s += "B"; return t + s; })", "AAB"},
        TestCase{R"(string f() { string s = "A"; string t = (s += "B"); s += "C"; return t + s; })", "ABABC"},
        TestCase{R"(string f() { string s = "A"; s += (s = "B"); return s; })", "BB"},
        TestCase{R"(string f() { string s = "a" + "b"; s += s; return s; })", "abab"},
        TestCase{R"(string f() { string s = "A"; s += "B" + "C"; return s; })", "ABC"},
        TestCase{R"(string f() { string s = "A"; return s + (s = "B"); })", "AB"},
        TestCase{R"(string f() { string s = ""; for (int i = 0; i < 40; i++) s += "xxx"; return s; })",
            std::string(120, 'x')},
        TestCase{R"(string f() { return "a\0b" + "\0c"; })", std::string("a\0b\0c", 5)},
        TestCase{R"(string g(string s) { return s + "!"; } string f() { return g("a" + "b") + "?"; })", "ab!?"},
    }) {
        SCOPED_TRACE(test.source);
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(test.source));
        for (int mode : {0, 1, 2, 3}) {
            SCOPED_TRACE(mode);
            lpcvm::CodeGenerationOptions options;
            options.use_local_string_buffer = (mode & 1) != 0;
            options.use_string_accumulator = (mode & 2) != 0;
            auto prog = compiler.generate_code(options);
            ASSERT_NE(prog, nullptr);
            lpcvm::Execution entry(std::make_shared<ManagedRuntime>());
            ASSERT_TRUE(prog->lookup_method("f", &entry));
            lpcvm::ReturnStack control;
            lpcvm::DataStack stack;
            stack.push_temp_string("caller");
            ASSERT_EQ(entry.execute(control, stack), 1);
            ASSERT_EQ(stack.size(), 2u);
            EXPECT_EQ(stack.fetch_temp_string(0), "caller");
            EXPECT_EQ(stack.string_at(1), test.expected);
            EXPECT_TRUE(control.empty());
        }
    }
}

TEST(LpcCompilerTest, StringCompoundAssignmentToGlobal) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(R"(
        string message;
        string f() {
            message = "A";
            string result = (message += "B");
            message += "C";
            return result + message;
        }
    )"));
    auto prog = compiler.generate_code();
    ASSERT_NE(prog, nullptr);
    auto receiver = lpcvm::create_shared<LpcObject>(runtime, prog);
    lpcvm::Execution entry(runtime);
    ASSERT_TRUE(prog->lookup_method("f", &entry));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    ASSERT_EQ(entry.with_object(receiver).execute(control, stack), 1);
    ASSERT_EQ(stack.size(), 1u);
    EXPECT_EQ(stack.fetch_temp_string(0), "ABABC");
    ASSERT_TRUE(std::holds_alternative<LpcStringRef>(receiver->variable_at(0).value));
    EXPECT_EQ(std::get<LpcStringRef>(receiver->variable_at(0).value)->view(), "ABC");
}

TEST(LpcCompilerTest, StringConstantsSurviveProgramAndRuntimeDestruction) {
    lpcvm::DataStack stack;
    {
        auto runtime = std::make_shared<ManagedRuntime>();
        LpcCompiler compiler;
        compiler.use_fabric(runtime);
        ASSERT_TRUE(compiler.parse(R"(
            string leaf() { return "hello"; }
            string caller() { string value = leaf(); return value; }
            string empty() { return ""; }
        )"));
        lpcvm::CodeGenerationOptions options;
        options.use_local_string_buffer = false; // keep the shared constant reference in the local
        auto prog = compiler.generate_code(options);
        ASSERT_NE(prog, nullptr);
        lpcvm::Execution entry(runtime);
        ASSERT_TRUE(prog->lookup_method("caller", &entry));
        lpcvm::ReturnStack control;
        ASSERT_EQ(entry.execute(control, stack), 1);
        ASSERT_EQ(entry.execute(control, stack), 1);
        ASSERT_EQ(stack.size(), 2u);
        ASSERT_TRUE(std::holds_alternative<LpcStringRef>(stack[0]));
        EXPECT_EQ(std::get<LpcStringRef>(stack[0]), std::get<LpcStringRef>(stack[1]));
        EXPECT_TRUE(control.empty());
        ASSERT_TRUE(prog->lookup_method("empty", &entry));
        ASSERT_EQ(entry.execute(control, stack), 1);
        EXPECT_TRUE(std::get<LpcStringRef>(stack.top())->empty());
        EXPECT_EQ(runtime->sweep_shared_strings(), 0u);
    }
    EXPECT_EQ(std::get<LpcStringRef>(stack[0])->view(), "hello");
    EXPECT_EQ(std::get<LpcStringRef>(stack[1])->view(), "hello");
    EXPECT_TRUE(std::get<LpcStringRef>(stack[2])->empty());
}

TEST(LpcCompilerTest, AssignsStringConstantsToGlobalsAndReturnsThem) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcObjectRef receiver;
    {
        LpcCompiler compiler;
        compiler.use_fabric(runtime);
        ASSERT_TRUE(compiler.parse(R"(
            string message;
            string set_message() {
                "discarded";
                message = "hello";
                return message;
            }
        )"));
        auto prog = compiler.generate_code();
        ASSERT_NE(prog, nullptr);
        receiver = lpcvm::create_shared<LpcObject>(runtime, prog);
        lpcvm::Execution entry(runtime);
        ASSERT_TRUE(prog->lookup_method("set_message", &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        ASSERT_EQ(entry.with_object(receiver).execute(control, stack), 1);
        ASSERT_EQ(stack.size(), 1u);
        ASSERT_TRUE(std::holds_alternative<LpcStringRef>(receiver->variable_at(0).value));
        EXPECT_EQ(std::get<LpcStringRef>(receiver->variable_at(0).value), std::get<LpcStringRef>(stack.top()));
    }
    EXPECT_EQ(std::get<LpcStringRef>(receiver->variable_at(0).value)->view(), "hello");
    runtime->sweep_shared_strings();
    EXPECT_EQ(std::get<LpcStringRef>(receiver->variable_at(0).value)->view(), "hello");
    receiver.reset();
    EXPECT_GT(runtime->sweep_shared_strings(), 0u);
    EXPECT_EQ(runtime->shared_string_allocation_size(), 0u);
}

TEST(LpcCompilerTest, MultipleFunctionBytecodeRanges) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        int first();
        int first() { return 11; }
        int second() { return 22; }
    )"));

    auto prog = compiler.generate_code();
    ASSERT_NE(prog, nullptr);
    lpcvm::Execution first;
    lpcvm::Execution second;
    ASSERT_TRUE(prog->lookup_method("first", &first));
    ASSERT_TRUE(prog->lookup_method("second", &second));
    EXPECT_EQ(first.length(), 6);
    EXPECT_EQ(second.length(), 6);
    EXPECT_EQ(prog->bytecode_size(), 12u);
    EXPECT_FALSE(prog->lookup_method("missing", nullptr));

    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    EXPECT_EQ(second.execute(control, stack), 1);
    ASSERT_EQ(stack.size(), 1);
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 22);

    EXPECT_EQ(first.execute(control, stack), 1);
    ASSERT_EQ(stack.size(), 2);
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 11);
}

TEST(LpcCompilerTest, NestedFunctionCallsPassArgumentsAndReturnValues) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        int leaf(int ignored) { return 42; }
        int middle() { return leaf(7); }
        int caller() { return middle(); }
    )"));

    auto prog = compiler.generate_code();
    ASSERT_NE(prog, nullptr);
    lpcvm::Execution caller;
    ASSERT_TRUE(prog->lookup_method("caller", &caller));

    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(SValue(int32_t{99}));
    EXPECT_EQ(caller.execute(control, stack), 1);
    ASSERT_EQ(stack.size(), 2);
    ASSERT_TRUE(std::holds_alternative<uint32_t>(stack.top()));
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 42);
    EXPECT_EQ(std::get<int32_t>(stack[0]), 99);
    EXPECT_TRUE(control.empty());
}

TEST(LpcCompilerTest, ArrowCallsRestoreCallerAndNormalizeResults) {
    auto caller_fabric = std::make_shared<ManagedRuntime>();
    auto callee_fabric = std::make_shared<ManagedRuntime>();
    LpcCompiler callee_compiler;
    callee_compiler.use_fabric(callee_fabric);
    ASSERT_TRUE(callee_compiler.parse(R"(
        int value;
        void set(int n) { value = n; }
        int leaf() { return value; }
        int get() { return leaf(); }
        mapping collect(int first, ...rest) { return rest; }
        string join(string text) { return text + "!"; }
        int padded(int a, int b) { if (b) return b; return a; }
    )"));
    auto callee_program = callee_compiler.generate_code();
    ASSERT_NE(callee_program, nullptr);
    lpcvm::ObjectRef callee = lpcvm::create_shared<LpcObject>(callee_fabric, callee_program);
    LpcCompiler compiler;
    compiler.use_fabric(caller_fabric);
    ASSERT_TRUE(compiler.parse(R"(
        int value;
        int calls;
        object select(object target) { calls += 1; return target; }
        int local() { return 3; }
        int run(object target) {
            value = 20;
            calls = 0;
            select(target)->set(7);
            return target->get() + local() + value + calls;
        }
        int using_run(object target) {
            value = 20;
            calls = 0;
            using (select(target)) {
                ->set(7);
                using (target) { ->set(8); }
                return ->get() + local() + value + calls;
            }
        }
        mapping keywords(object target) { return target->collect(7, 11, label = "ok"); }
        string text(object target) { return target->join("hello" + " world") + "?"; }
        int padded(object target) { return target->padded(8) + target->padded(1, 2, 99); }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto caller = lpcvm::create_shared<LpcObject>(caller_fabric, program);
    for (const auto* method : {"run", "using_run", "keywords", "text", "padded"}) {
        SCOPED_TRACE(method);
        lpcvm::Execution code(caller_fabric);
        ASSERT_TRUE(program->lookup_method(method, &code));
        code.with_object(caller);
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(int32_t{99});
        stack.push(callee);
        ASSERT_EQ(code.execute(control, stack, 1), 1);
        ASSERT_EQ(stack.size(), 2u);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 99);
        EXPECT_TRUE(control.empty());
        EXPECT_EQ(code.prog_, program.get());
        EXPECT_EQ(code.fabric_, caller_fabric);
        EXPECT_EQ(code.obj_ref_, lpcvm::ObjectRef(caller));
        if (std::string_view(method) == "run")
            EXPECT_EQ(std::get<int64_t>(stack.top()), 31);
        else if (std::string_view(method) == "using_run")
            EXPECT_EQ(std::get<int64_t>(stack.top()), 32);
        else if (std::string_view(method) == "text")
            EXPECT_EQ(stack.top_string(), "hello world!?");
        else if (std::string_view(method) == "padded")
            EXPECT_EQ(std::get<uint32_t>(stack.top()), 10u);
        else {
            auto mapping = std::get<LpcMappingRef>(stack.top());
            ASSERT_EQ(mapping->size(), 2u);
            const auto* positional = mapping->find({SValue(uint32_t{1})});
            ASSERT_NE(positional, nullptr);
            EXPECT_EQ(std::get<uint32_t>(positional->value), 11u);
            const auto* keyword = mapping->find({SValue(callee_fabric->make_shared_string("label"))});
            ASSERT_NE(keyword, nullptr);
            EXPECT_EQ(std::get<LpcStringRef>(keyword->value)->view(), "ok");
        }
    }
}

TEST(LpcCompilerTest, CachedInheritedRemoteCallsUseReceiverStateAndKeywords) {
    auto caller_fabric = std::make_shared<ManagedRuntime>();
    auto target_fabric = std::make_shared<ManagedRuntime>();
    LpcCompiler target_compiler;
    target_compiler.use_fabric(target_fabric);
    ASSERT_TRUE(target_compiler.parse(R"(
        int value = 7;
        int get(int n, ...args) { return value + n + args["add"]; }
    )"));
    auto parent = target_compiler.generate_code();
    ASSERT_NE(parent, nullptr);
    auto middle = std::make_shared<ObjectClass>(2);
    middle->inherit_from(parent);
    auto child = std::make_shared<ObjectClass>(3);
    child->inherit_from(middle);
    auto first = lpcvm::create_shared<LpcObject>(target_fabric, child);
    auto second = lpcvm::create_shared<LpcObject>(target_fabric, child);
    second->variable_at(5).value = uint32_t{50};

    LpcCompiler caller_compiler;
    caller_compiler.use_fabric(caller_fabric);
    ASSERT_TRUE(caller_compiler.parse(
        "int run(object target) { return target->get(3, add = 4); }"));
    auto caller = caller_compiler.generate_code();
    ASSERT_NE(caller, nullptr);
    lpcvm::Execution entry(caller_fabric);
    ASSERT_TRUE(caller->lookup_method("run", &entry));
    for (int i = 0; i < 4; ++i) {
        lpcvm::DataStack stack;
        lpcvm::ReturnStack control;
        stack.push(lpcvm::ObjectHandle(i % 2 ? second : first));
        ASSERT_EQ(entry.execute(control, stack, 1), 1);
        EXPECT_EQ(numeric_value(stack.top()), i % 2 ? 57 : 14);
        EXPECT_TRUE(control.empty());
    }
}

TEST(LpcCompilerTest, CallsNormalizeArgumentCountsBeforeAllocatingLocals) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        int inner(int a, int b) {
            int local;
            local = 20;
            if (b) { } else b = 3;
            return a + b + local;
        }
        int no_params() { int local; local = 5; return local; }
        int outer(int n) {
            int local;
            local = 10;
            return inner(n) + inner(n, 2, 99) + no_params(8) + local;
        }
    )"));
    auto prog = compiler.generate_code();
    ASSERT_NE(prog, nullptr);
    lpcvm::Execution outer;
    ASSERT_TRUE(prog->lookup_method("outer", &outer));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(int32_t{99});
    stack.push(int32_t{4});
    stack.push(int32_t{77});
    ASSERT_EQ(outer.execute(control, stack, 2), 1);
    ASSERT_EQ(stack.size(), 2u);
    EXPECT_EQ(std::get<int32_t>(stack[0]), 99);
    EXPECT_EQ(std::get<int64_t>(stack.top()), 68);
    EXPECT_TRUE(control.empty());
}

TEST(LpcCompilerTest, VarargsCollectPositionalAndKeywordArguments) {
    for (const auto* arguments : {"7, 11, 22, label = 33", "7, 11, 22",
                                  "7, label = 33", "label = 33", "7", ""}) {
        SCOPED_TRACE(arguments);
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(std::string(R"(
            mapping collect(int first, ...rest) { int local; local = 99; return rest; }
            mapping caller() { return collect()").append(arguments).append("); }")));
        auto program = compiler.generate_code();
        ASSERT_NE(program, nullptr);
        lpcvm::Execution code(std::make_shared<ManagedRuntime>());
        ASSERT_TRUE(program->lookup_method("caller", &code));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(int32_t{99});
        ASSERT_EQ(code.execute(control, stack), 1);
        ASSERT_EQ(stack.size(), 2u);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 99);
        EXPECT_TRUE(control.empty());
        auto mapping = std::get<LpcMappingRef>(stack.top());
        const bool positional = std::string_view(arguments).find("11") != std::string_view::npos;
        const bool keywords = std::string_view(arguments).find("label") != std::string_view::npos;
        EXPECT_EQ(mapping->size(), (positional ? 2u : 0u) + (keywords ? 1u : 0u));
        if (positional) {
            for (uint32_t i = 1; i <= 2; ++i) {
                const auto* value = mapping->find({SValue(i)});
                ASSERT_NE(value, nullptr);
                EXPECT_EQ(std::get<uint32_t>(value->value), i * 11);
            }
        }
        if (keywords) {
            const auto* value = mapping->find({code.fabric_->make_shared_string("label")});
            ASSERT_NE(value, nullptr);
            EXPECT_EQ(std::get<uint32_t>(value->value), 33);
        }
    }
}

TEST(LpcCompilerTest, KeywordMappingAndVarargsPreserveEvaluationAndStrings) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        mapping collect(...rest) { return rest; }
        mapping forward(mapping values) { return values; }
        string caller() {
            int n; n = 0;
            mapping values = collect((n = n + 1), "a" + "b",
                label = "c" + "d", order = (n = n + 1));
            mapping wrapped = collect(values);
            mapping keywords = forward(value = "e" + "f");
            if (values[0] != 1 || values["order"] != 2 || n != 2) return "wrong order";
            return wrapped[0][1] + values["label"] + keywords["value"];
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    lpcvm::Execution code(std::make_shared<ManagedRuntime>());
    ASSERT_TRUE(program->lookup_method("caller", &code));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    ASSERT_EQ(code.execute(control, stack), 1);
    ASSERT_EQ(stack.size(), 1u);
    EXPECT_EQ(stack.top_string(), "abcdef");
    EXPECT_TRUE(control.empty());
}

TEST(LpcCompilerTest, HostVarargsPreserveTemporaryStrings) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse("mapping collect(int first, ...rest) { return rest; }"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    lpcvm::Execution code(std::make_shared<ManagedRuntime>());
    ASSERT_TRUE(program->lookup_method("collect", &code));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push_temp_string("caller");
    stack.push_temp_string("fixed");
    stack.push_temp_string("extra");
    ASSERT_EQ(code.execute(control, stack, 2), 1);
    ASSERT_EQ(stack.size(), 2u);
    EXPECT_EQ(stack.string_at(0), "caller");
    auto mapping = std::get<LpcMappingRef>(stack.top());
    const auto* value = mapping->find({SValue(uint32_t{1})});
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(std::get<LpcStringRef>(value->value)->view(), "extra");
}

TEST(LpcCompilerTest, MissingAndSurplusHostArgumentsPreserveStrings) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        string first(string a, string b) { string local; local = a; return local; }
        int missing(int a) { if (a) return a; return 7; }
    )"));
    auto prog = compiler.generate_code();
    ASSERT_NE(prog, nullptr);
    lpcvm::Execution first(std::make_shared<ManagedRuntime>());
    lpcvm::Execution missing;
    ASSERT_TRUE(prog->lookup_method("first", &first));
    ASSERT_TRUE(prog->lookup_method("missing", &missing));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push_temp_string("caller");
    stack.push_temp_string("kept");
    stack.push_temp_string("second");
    stack.push_temp_string("surplus");
    ASSERT_EQ(first.execute(control, stack, 3), 1);
    ASSERT_EQ(stack.size(), 2u);
    EXPECT_EQ(stack.string_at(0), "caller");
    EXPECT_EQ(stack.top_string(), "kept");
    ASSERT_EQ(missing.execute(control, stack), 1);
    ASSERT_EQ(stack.size(), 3u);
    EXPECT_EQ(stack.string_at(0), "caller");
    EXPECT_EQ(stack.string_at(1), "kept");
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 7u);
    EXPECT_TRUE(control.empty());
}

TEST(LpcCompilerTest, BytecodeGenerationContext) {
    // construct an AST of binary addition
    ManagedRuntime fabric;
    ConstTable consts(fabric);
    auto c1 = consts.find_or_add(int32_t{1});
    ASTNode root = AST::BinaryOp{
        oparg::ADD,
        std::make_unique<ASTNode>(AST::NumericConst{int32_t{1}, c1}),
        std::make_unique<ASTNode>(AST::NumericConst{int32_t{1}, c1})
    };
    ObjectClass prog(0, &consts);

    std::vector<uint8_t> bytecode;
    lpcvm::Bytecode bgen(bytecode);

    bgen.emit_statement(root); // do a statenebt "1 + 1;" should not leave result on the stack
    bgen.emit_expression(root); // do a 1 + 1 expression, should leave result on the stack
    bgen.emit(F_BINARY_OP, oparg::ADD); // push result of arg#1 + (1 + 1)
    bgen.emit(F_RETURN, 1); // return the top of the stack

    lpcvm::Execution view(bytecode.data(), bytecode.size(), &prog);
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(SValue(int32_t{1})); // argument 1
    EXPECT_EQ(view.execute(control, stack, 1), 1);
    ASSERT_EQ(stack.size(), 1);
    ASSERT_TRUE(std::holds_alternative<int32_t>(stack.top()));
    EXPECT_EQ(std::get<int32_t>(stack.top()), 3); // result of arg#1 + (1 + 1)

    // now we have 3 on top of the stack
    EXPECT_EQ(view.execute(control, stack, 1), 1);
    ASSERT_EQ(stack.size(), 1);
    ASSERT_TRUE(std::holds_alternative<int32_t>(stack.top()));
    EXPECT_EQ(std::get<int32_t>(stack.top()), 5); // result of 3 + (1 + 1) again
}

TEST(LpcCompilerTest, BlockLocalAllocation) {
    struct TestCase {
        const char* source;
        std::size_t num_params;
        std::vector<uint8_t> expected;
    };
    LpcCompiler compiler;
    for (const auto& test : {
        TestCase{"void f() { {} }", 0, {F_ADJUST_ARGS, 0}},
        TestCase{"void f(int p) { int a; { int b; { int c, d; } } { int e; } int later; }", 1,
            {F_ADJUST_ARGS, 1, F_PUSH_N, 2, F_PUSH_N, 1, F_PUSH_N, 2, F_POP_N, 2, F_POP_N, 1,
             F_PUSH_N, 1, F_POP_N, 1, F_POP_N, 2}},
        TestCase{"void f(int p) { { int a; } }", 1,
            {F_ADJUST_ARGS, 1, F_PUSH_N, 1, F_POP_N, 1}},
    }) {
        // parse the test source code
        SCOPED_TRACE(test.source);
        ASSERT_TRUE(compiler.parse(test.source));
        const auto& defs = std::get<AST::Program>(compiler.get_ast()->node).defs;
        const auto& function = std::get<AST::FunctionDef>(defs.front().node);

        // Generate the function body, excluding parameters from local allocation.
        std::vector<uint8_t> bytecode;
        lpcvm::Bytecode generator(bytecode);
        generator.emit_block(std::get<AST::Block>(function.body->node), test.num_params);
        EXPECT_EQ(bytecode, test.expected);

        // execute bytecode
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(SValue(int32_t{99}));
        stack.push_n(test.num_params);
        lpcvm::Execution view(bytecode.data(), bytecode.size(), nullptr);
        EXPECT_EQ(view.execute(control, stack, test.num_params), 0);
        ASSERT_EQ(stack.size(), 1);
        EXPECT_EQ(std::get<int32_t>(stack.top()), 99);
    }
}

TEST(LpcCompilerTest, ReturnFromNestedBlockCleansUpLocals) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        int f(int p) {
            int a;
            { int b; return 42; }
        }
    )"));
    auto prog = compiler.generate_code();
    ASSERT_NE(prog, nullptr);
    lpcvm::Execution entry;
    ASSERT_TRUE(prog->lookup_method("f", &entry));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(SValue(int32_t{99}));
    stack.push(SValue(int32_t{7})); // argument for the function
    EXPECT_EQ(entry.execute(control, stack, 1), 1); // call f(7) -> should return 42
    ASSERT_EQ(stack.size(), 2); // argument popped, result pushed
    EXPECT_EQ(std::get<int32_t>(stack[0]), 99);
    ASSERT_TRUE(std::holds_alternative<uint32_t>(stack.top()));
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 42);
}

TEST(LpcCompilerTest, IfElseStatement) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        int f(int p) {
            if (p)
                return 1;
            else
                return 2;
        }
    )"));
    auto prog = compiler.generate_code();
    ASSERT_NE(prog, nullptr);

    lpcvm::Execution entry;
    ASSERT_TRUE(prog->lookup_method("f", &entry));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(SValue(int32_t{99}));
    stack.push(SValue(int32_t{0})); // argument for the function
    EXPECT_EQ(entry.execute(control, stack, 1), 1); // call f(0) -> should return 2
    ASSERT_EQ(stack.size(), 2); // argument popped, result pushed
    EXPECT_EQ(std::get<int32_t>(stack[0]), 99);
    ASSERT_TRUE(std::holds_alternative<uint32_t>(stack.top()));
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 2);
}

TEST(LpcCompilerTest, LoopStatements) {
    struct TestCase {
        const char* source;
        int32_t arg;
    };
    for (const auto& test : {
        TestCase{"int f(int p) { while (p) break; return 7; }", 1},
        TestCase{"int f(int p) { while (p) { int a; break; } return 7; }", 1},
        TestCase{"int f(int p) { while (p) { int a; { int b; break; } } return 7; }", 1},
        TestCase{"int f(int p) { while (p) return 7; return 7; }", 1},
        TestCase{"int f(int p) { while (p) return 1; return 7; }", 0},
        TestCase{"int f(int p) { do { int a; break; } while (p); return 7; }", 1},
        TestCase{"int f(int p) { do { int a; continue; } while (p); return 7; }", 0},
        TestCase{"int f(int p) { for (;p;) { int a; continue; } return 7; }", 0},
        TestCase{"int f(int p) { for (;;) { int a; break; } return 7; }", 0},
    }) {
        SCOPED_TRACE(test.source);
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(test.source));
        auto prog = compiler.generate_code();
        ASSERT_NE(prog, nullptr);
        lpcvm::Execution entry;
        ASSERT_TRUE(prog->lookup_method("f", &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(SValue(int32_t{99}));
        stack.push(SValue(test.arg));
        EXPECT_EQ(entry.execute(control, stack, 1), 1);
        ASSERT_EQ(stack.size(), 2);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 99);
        EXPECT_EQ(std::get<uint32_t>(stack.top()), 7);
    }
}

TEST(LpcCompilerTest, ForeachBindingsAndControlFlow) {
    struct Case { const char* body; int expected; };
    for (const auto& test : {
        Case{"int sum = 0; foreach (int v in ({1, 2, 3})) sum += v; return sum;", 6},
        Case{"int sum = 0; foreach (int i, int v in ({4, 5})) sum += i * 10 + v; return sum;", 19},
        Case{"int sum = 0; foreach (int k, int v in ([1: 2, 3: 4])) sum += k + v; return sum;", 10},
        Case{"int sum = 0; foreach (int v in ([1: 2, 3: 4])) sum += v; return sum;", 6},
        Case{"int sum = 0; foreach (int v in ({})) sum++; foreach (int v in ([])) sum++; return sum;", 0},
        Case{"int v; int sum = 0; foreach (v in ({1, 2, 3})) { if (v == 2) continue; if (v == 3) break; sum += v; } return sum * 10 + v;", 13},
        Case{"int sum = 0; foreach (int a in ({1, 2})) { foreach (int b in ({3, 4})) { int x = 1; if (b == 3) continue; sum += a + b + x; } } return sum;", 13},
        Case{"int sum = 0; foreach (int v in ({1, 2, 3})) { switch (v) { case 1: continue; case 2: break; } sum += v; } return sum;", 5},
        Case{"mixed a = ({0, 0}); int i = 0; foreach (a[i++] in ({7, 8})) {} return a[0] * 10 + a[1];", 78},
        Case{"mixed a = ({0, 0}); int i; foreach (i, a[i] in ({7, 8})) {} return a[0] * 10 + a[1];", 78},
        Case{"mixed a = ({1, 2}); int sum = 0; foreach (int v in (a = a)) { a = ({}); sum += v; } return sum;", 3},
        Case{"int calls = 0; mixed a = ({1, 2}); int sum = 0; foreach (int v in (calls++, a)) sum += v; return calls * 10 + sum;", 13},
        Case{"mapping m = ([0: 1, 1: 2]); int sum = 0; foreach (int k, int v in m) { sum += v; if (k == 0) { m[1] = 4; m[2] = 8; } } return sum;", 13},
        Case{"mapping m = ([\"a\": 1, \"b\": 2]); int sum = 0; foreach (string k, int v in m) sum += m[k] + v; return sum;", 6},
        Case{"foreach (int v in ({7})) { int x = 2; return v + x; } return 0;", 9},
    }) {
        SCOPED_TRACE(test.body);
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(std::string("int f() { ") + test.body + " }"));
        auto program = compiler.generate_code();
        ASSERT_NE(program, nullptr);
        lpcvm::Execution code(std::make_shared<ManagedRuntime>());
        ASSERT_TRUE(program->lookup_method("f", &code));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(int32_t{99});
        int returned = 0;
        ASSERT_NO_THROW(returned = code.execute(control, stack));
        ASSERT_EQ(returned, 1);
        ASSERT_EQ(stack.size(), 2u);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 99);
        EXPECT_TRUE(control.empty());
        std::visit([&](const auto& value) {
            if constexpr (std::is_arithmetic_v<std::decay_t<decltype(value)>>)
                EXPECT_EQ(value, test.expected);
            else
                ADD_FAILURE() << "Expected numeric result";
        }, stack.top());
    }
}

TEST(LpcCompilerTest, ForeachEvaluatesCollectionOnce) {
    auto fabric = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse(R"(
        int calls;
        mixed get_items() { calls++; return ({1, 2, 3}); }
        int f() {
            calls = 0;
            int sum = 0;
            foreach (int v in get_items()) sum += v;
            return calls * 10 + sum;
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    lpcvm::Execution code(fabric);
    auto receiver = lpcvm::create_shared<LpcObject>(code.fabric_, program);
    code.with_object(receiver);
    ASSERT_TRUE(program->lookup_method("f", &code));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    ASSERT_EQ(code.execute(control, stack), 1);
    ASSERT_EQ(stack.size(), 1u);
    std::visit([](const auto& value) {
        if constexpr (std::is_arithmetic_v<std::decay_t<decltype(value)>>)
            EXPECT_EQ(value, 16);
        else
            ADD_FAILURE() << "Expected numeric result";
    }, stack.top());
}

TEST(LpcCompilerTest, ForeachRejectsInvalidInputs) {
    for (const auto* source : {
        "int f() { foreach (int v in ({1})) {} return v; }",
        "int f() { foreach (int v, int v in ({1})) {} return 0; }",
    }) {
        LpcCompiler compiler;
        EXPECT_FALSE(compiler.parse(source));
    }
    {
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse("int f() { foreach ((1 + 2) in ({1})) {} return 0; }"));
        EXPECT_EQ(compiler.generate_code(), nullptr);
    }
    {
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse("int f() { foreach (int v in 123) {} return 0; }"));
        auto program = compiler.generate_code();
        ASSERT_NE(program, nullptr);
        lpcvm::Execution code(std::make_shared<ManagedRuntime>());
        ASSERT_TRUE(program->lookup_method("f", &code));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        EXPECT_THROW(code.execute(control, stack), std::runtime_error);
    }
}

TEST(LpcCompilerTest, SwitchMatchesScalarValues) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(R"(
        int f(mixed x) {
            switch (x) {
                int local;
                case 0: return 10;
                case 1: return 11;
                case 1.0: return 12;
                case "ab": return 13;
                default: return 14;
            }
        }
        int temporary() { return f("a" + "b"); }
    )"));
    auto prog = compiler.generate_code();
    ASSERT_NE(prog, nullptr) << (compiler.messages().empty() ? "" : compiler.messages().back().text);
    lpcvm::Execution entry(runtime);
    ASSERT_TRUE(prog->lookup_method("f", &entry));
    auto buffer = runtime->make_buffer();
    buffer->data = "ab";
    auto object = lpcvm::create_shared<LpcObject>(runtime, prog);
    lpcvm::ObjectHandle expired;
    {
        auto temporary = lpcvm::create_shared<LpcObject>(runtime, prog);
        expired = lpcvm::ObjectHandle(temporary);
    }
    struct TestCase {
        SValue value;
        uint32_t expected;
    };
    for (const auto& test : std::vector<TestCase>{
        {std::monostate{}, 10}, {int32_t{0}, 10}, {uint64_t{0}, 10},
        {float{0}, 10}, {double{-0.0}, 10}, {int32_t{1}, 11},
        {int64_t{1}, 11}, {uint64_t{1}, 11}, {double{1}, 12},
        {float{1}, 14}, {int32_t{-1}, 14}, {uint64_t{UINT64_MAX}, 14},
        {runtime->make_shared_string("ab"), 13}, {buffer, 13},
        {lpcvm::ObjectHandle(object), 14}, {expired, 10},
        {runtime->make_shared_string("other"), 14}
    }) {
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(SValue(int32_t{99}));
        stack.push(test.value);
        ASSERT_EQ(entry.execute(control, stack, 1), 1);
        ASSERT_EQ(stack.size(), 2u);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 99);
        EXPECT_EQ(std::get<uint32_t>(stack.top()), test.expected);
        EXPECT_TRUE(control.empty());
    }
    ASSERT_TRUE(prog->lookup_method("temporary", &entry));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    ASSERT_EQ(entry.execute(control, stack), 1);
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 13u);
}

TEST(LpcCompilerTest, SwitchFallthroughAndSingleEvaluation) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        int f(int x) {
            int result = 0;
            switch (x++) {
                default: result = 9; break;
                case 0: result += 1;
                case 1: result += 2; break;
            }
            return x * 10 + result;
        }
    )"));
    auto prog = compiler.generate_code();
    ASSERT_NE(prog, nullptr);
    lpcvm::Execution entry;
    ASSERT_TRUE(prog->lookup_method("f", &entry));
    for (const auto& [arg, expected] : {
        std::pair{int32_t{0}, int64_t{13}}, {int32_t{1}, int64_t{22}},
        {int32_t{7}, int64_t{89}}
    }) {
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(SValue(arg));
        ASSERT_EQ(entry.execute(control, stack, 1), 1);
        ASSERT_EQ(stack.size(), 1u);
        std::visit([&](const auto& value) {
            if constexpr (std::is_arithmetic_v<std::decay_t<decltype(value)>>)
                EXPECT_EQ(static_cast<int64_t>(value), expected);
            else
                ADD_FAILURE() << "non-numeric result";
        }, stack.top());
    }
}

TEST(LpcCompilerTest, SwitchStackedLabelsAndNoMatch) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        int f(int x) {
            int result = 5;
            switch (x) {
                int local;
                case 1: case 2: result = 8; break;
            }
            switch (x) case 3: result = 9;
            return result;
        }
    )"));
    auto prog = compiler.generate_code();
    ASSERT_NE(prog, nullptr);
    lpcvm::Execution entry;
    ASSERT_TRUE(prog->lookup_method("f", &entry));
    for (const auto& [arg, expected] : {
        std::pair{int32_t{0}, uint32_t{5}}, {int32_t{1}, uint32_t{8}},
        {int32_t{2}, uint32_t{8}}, {int32_t{3}, uint32_t{9}}
    }) {
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(SValue(int32_t{99}));
        stack.push(SValue(arg));
        ASSERT_EQ(entry.execute(control, stack, 1), 1);
        ASSERT_EQ(stack.size(), 2u);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 99);
        EXPECT_EQ(std::get<uint32_t>(stack.top()), expected);
    }
}

TEST(LpcCompilerTest, SwitchBreakContinueAndLocalScopes) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        int f(int x) {
            int i = 0;
            int total = 0;
            while (i < 4) {
                i++;
                switch (i) {
                    int local;
                    case 1: { int extra; continue; }
                    case 2:
                        switch (x) {
                            case 1: total += 10; break;
                            default: total += 20;
                        }
                        total += 1;
                        break;
                    case 3: while (1) { int inner; break; } total += 3; break;
                    default: total += 4;
                }
                total += 100;
            }
            return total;
        }
    )"));
    auto prog = compiler.generate_code();
    ASSERT_NE(prog, nullptr) << (compiler.messages().empty() ? "" : compiler.messages().back().text);
    lpcvm::Execution entry;
    ASSERT_TRUE(prog->lookup_method("f", &entry));
    for (const auto& [arg, expected] : {std::pair{1, 318}, {0, 328}}) {
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(SValue(int32_t{99}));
        stack.push(SValue(int32_t{arg}));
        ASSERT_EQ(entry.execute(control, stack, 1), 1);
        ASSERT_EQ(stack.size(), 2u);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 99);
        std::visit([&](const auto& value) {
            if constexpr (std::is_arithmetic_v<std::decay_t<decltype(value)>>)
                EXPECT_EQ(static_cast<int64_t>(value), expected);
            else
                ADD_FAILURE() << "non-numeric result";
        }, stack.top());
    }
}

TEST(LpcCompilerTest, SwitchRejectsInvalidLabelsAndCompoundValues) {
    for (const auto* source : {
        "int f(int x) { switch (x) { case 1: break; case 1: break; } return 0; }",
        "int f(int x) { switch (x) { case 0: break; case 0.0: break; } return 0; }",
        "int f(int x) { switch (x) { case \"a\": break; case \"a\": break; } return 0; }",
        "int f(int x) { switch (x) { default: break; default: break; } return 0; }",
        "int f(int x) { switch (x) { { case 1: break; } } return 0; }",
        "int f(int x) { switch (x) { case 1: { case 2: break; } } return 0; }",
        "int f(int x) { switch (x) { if (x) case 1: break; } return 0; }",
        "int f(int x) { switch (x) { foreach (x in x) case 1: break; } return 0; }",
        "int f(int x) { switch (x) { catch { case 1: break; }; } return 0; }",
        "int f(int x) { switch (x) { switch (catch { case 1: break; }) {} } return 0; }",
        "int f(int x) { switch (x) { case 1: continue; } return 0; }"
    }) {
        SCOPED_TRACE(source);
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(source));
        EXPECT_EQ(compiler.generate_code(), nullptr);
        EXPECT_FALSE(compiler.messages().empty());
    }
    auto runtime = std::make_shared<ManagedRuntime>();
    for (const auto* source : {
        "int f() { switch (({1})) { default: break; } return 0; }",
        "int f() { switch (([])) {} return 0; }"
    }) {
        SCOPED_TRACE(source);
        LpcCompiler compiler;
        compiler.use_fabric(runtime);
        ASSERT_TRUE(compiler.parse(source));
        auto prog = compiler.generate_code();
        ASSERT_NE(prog, nullptr);
        lpcvm::Execution entry(runtime);
        ASSERT_TRUE(prog->lookup_method("f", &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        EXPECT_THROW(entry.execute(control, stack), std::runtime_error);
    }
}

TEST(LpcCompilerTest, ShortCircuitLogicalOperators) {
    struct TestCase {
        const char* source;
        int32_t arg;
        int64_t expected;
    };
    // the division by zero must never be evaluated when the operator short-circuits
    for (const auto& test : {
        TestCase{"int f(int p) { return p && 5; }", 1, 5},
        TestCase{"int f(int p) { return p && 5; }", 0, 0},
        TestCase{"int f(int p) { return p || 5; }", 0, 5},
        TestCase{"int f(int p) { return p || 5; }", 3, 3},
        TestCase{"int f(int p) { return p && 1 / 0; }", 0, 0},
        TestCase{"int f(int p) { return p || 1 / 0; }", 2, 2},
        TestCase{"int f(int p) { return p || p && 1 / 0; }", 0, 0},
        TestCase{"int f(int p) { return (p || 0) && 7; }", 4, 7},
        TestCase{"int f(int p) { if (p && 1) return 8; return 9; }", 1, 8},
        TestCase{"int f(int p) { if (p || 0) return 8; return 9; }", 0, 9},
    }) {
        SCOPED_TRACE(test.source);
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(test.source));
        auto prog = compiler.generate_code();
        ASSERT_NE(prog, nullptr);
        lpcvm::Execution entry;
        ASSERT_TRUE(prog->lookup_method("f", &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(SValue(test.arg));
        EXPECT_EQ(entry.execute(control, stack, 1), 1);
        ASSERT_EQ(stack.size(), 1);
        std::visit([&](const auto& v) {
            if constexpr (std::is_arithmetic_v<std::decay_t<decltype(v)>>)
                EXPECT_EQ(static_cast<int64_t>(v), test.expected);
            else
                ADD_FAILURE() << "non-numeric result";
        }, stack.top());
    }
}

TEST(LpcCompilerTest, UnaryOperators) {
    struct TestCase {
        const char* source;
        int32_t arg;
        int64_t expected;
    };
    for (const auto& test : {
        TestCase{"int f(int p) { return -p; }", 5, -5},
        TestCase{"int f(int p) { return ~p; }", 5, -6},
        TestCase{"int f(int p) { return !p; }", 0, 1},
        TestCase{"int f(int p) { return !p; }", 7, 0},
        TestCase{"int f(int p) { return - -p; }", 3, 3},
        TestCase{"int f(int p) { return !!p; }", 9, 1},
        TestCase{"int f(int p) { return -p * p; }", 4, -16},
        TestCase{"int f(int p) { return -p + 10; }", 4, 6},
        TestCase{"int f(int p) { return p - 10; }", 4, -6},
        TestCase{"int f(int p) { return 10 - p; }", 4, 6},
        TestCase{"int f(int p) { return p < 10; }", 4, 1},
        TestCase{"int f(int p) { return p == 4; }", 4, 1},
        TestCase{"int f(int p) { return (p & 6) | 1; }", 4, 5},
        TestCase{"int f(int p) { if (!p) return 1; return 2; }", 0, 1},
        TestCase{"int f(int p) { return !p && 5; }", 0, 5},
    }) {
        SCOPED_TRACE(test.source);
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(test.source));
        auto prog = compiler.generate_code();
        ASSERT_NE(prog, nullptr);
        lpcvm::Execution entry;
        ASSERT_TRUE(prog->lookup_method("f", &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(SValue(test.arg));
        EXPECT_EQ(entry.execute(control, stack, 1), 1);
        ASSERT_EQ(stack.size(), 1);
        std::visit([&](const auto& v) {
            if constexpr (std::is_arithmetic_v<std::decay_t<decltype(v)>>)
                EXPECT_EQ(static_cast<int64_t>(v), test.expected);
            else
                ADD_FAILURE() << "non-numeric result";
        }, stack.top());
    }
}

TEST(LpcCompilerTest, TernaryOperator) {
    struct TestCase {
        const char* source;
        int32_t arg;
        int64_t expected;
    };
    // the untaken branch contains a division by zero that must not be evaluated
    for (const auto& test : {
        TestCase{"int f(int p) { return p ? 1 : 2; }", 1, 1},
        TestCase{"int f(int p) { return p ? 1 : 2; }", 0, 2},
        TestCase{"int f(int p) { return p ? 1 : 1 / 0; }", 3, 1},
        TestCase{"int f(int p) { return p ? 1 / 0 : 2; }", 0, 2},
        TestCase{"int f(int p) { return p ? 1 : p ? 2 : 3; }", 0, 3},
        TestCase{"int f(int p) { return p == 1 ? 10 : p == 2 ? 20 : 30; }", 2, 20},
        TestCase{"int f(int p) { return (p ? 1 : 2) + 10; }", 0, 12},
        TestCase{"int f(int p) { int a = p ? 5 : 6; return a; }", 1, 5},
        TestCase{"int f(int p) { int a = 0; a = p ? 5 : 6; return a; }", 0, 6},
        TestCase{"int f(int p) { return p && 1 ? 7 : 8; }", 1, 7},
    }) {
        SCOPED_TRACE(test.source);
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(test.source));
        auto prog = compiler.generate_code();
        ASSERT_NE(prog, nullptr);
        lpcvm::Execution entry;
        ASSERT_TRUE(prog->lookup_method("f", &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(SValue(test.arg));
        EXPECT_EQ(entry.execute(control, stack, 1), 1);
        ASSERT_EQ(stack.size(), 1);
        std::visit([&](const auto& v) {
            if constexpr (std::is_arithmetic_v<std::decay_t<decltype(v)>>)
                EXPECT_EQ(static_cast<int64_t>(v), test.expected);
            else
                ADD_FAILURE() << "non-numeric result";
        }, stack.top());
    }
}

TEST(LpcCompilerTest, CompoundAssignments) {
    struct TestCase {
        const char* source;
        int32_t expected;
    };
    for (const auto& test : {
        TestCase{"int f(int p) { int a = 5; return a += (a = 3); }", 6},
        TestCase{"int f(int p) { int a = 5; return a -= (a = 3); }", 0},
        TestCase{"int f(int p) { int a = 5; return a += a++; }", 11},
        TestCase{"int f(int p) { int a = 5; return a - (a = 3); }", 2},
        TestCase{"int f(int p) { int a = 5; int b = 0; b = a = 3; return a + b; }", 6},
        TestCase{"int f(int p) { int a = 5; a += 3; return a; }", 8},
        TestCase{"int f(int p) { int a = 5; a -= 3; return a; }", 2},
        TestCase{"int f(int p) { int a = 5; a *= 3; return a; }", 15},
        TestCase{"int f(int p) { int a = 9; a /= 2; return a; }", 4},
        TestCase{"int f(int p) { int a = 9; a %= 4; return a; }", 1},
        TestCase{"int f(int p) { int a = 12; a &= 10; return a; }", 8},
        TestCase{"int f(int p) { int a = 12; a |= 3; return a; }", 15},
        TestCase{"int f(int p) { int a = 12; a ^= 5; return a; }", 9},
        TestCase{"int f(int p) { int a = 3; a <<= 2; return a; }", 12},
        TestCase{"int f(int p) { int a = 12; a >>= 2; return a; }", 3},
        TestCase{"int f(int p) { int a = 1; int b = (a += 4); return a + b; }", 10},
        TestCase{"int f(int p) { int a = 5; ++a; return a; }", 6},
        TestCase{"int f(int p) { int a = 5; a++; return a; }", 6},
        TestCase{"int f(int p) { int a = 5; --a; return a; }", 4},
        TestCase{"int f(int p) { int a = 5; a--; return a; }", 4},
        TestCase{"int f(int p) { int a = 5; int b = a++; return a * 10 + b; }", 65},
        TestCase{"int f(int p) { int a = 5; int b = ++a; return a * 10 + b; }", 66},
        TestCase{"int f(int p) { int a = 5; int b = a--; return a * 10 + b; }", 45},
        TestCase{"int f(int p) { int a = 5; int b = --a; return a * 10 + b; }", 44},
        TestCase{"int f(int p) { int n = 0; for (int i = 3; i; i--) n++; return n; }", 3},
    }) {
        SCOPED_TRACE(test.source);
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(test.source));
        auto prog = compiler.generate_code();
        ASSERT_NE(prog, nullptr);
        lpcvm::Execution entry;
        ASSERT_TRUE(prog->lookup_method("f", &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(SValue(int32_t{0}));
        EXPECT_EQ(entry.execute(control, stack, 1), 1);
        ASSERT_EQ(stack.size(), 1);
        std::visit([&](const auto& v) {
            if constexpr (std::is_arithmetic_v<std::decay_t<decltype(v)>>)
                EXPECT_EQ(static_cast<int64_t>(v), test.expected);
            else
                ADD_FAILURE() << "non-numeric result";
        }, stack.top());
    }
}

TEST(LpcCompilerTest, LoopsWithAssignment) {
    struct TestCase {
        const char* source;
        uint32_t expected;
    };
    for (const auto& test : {
        TestCase{"int f(int p) { int i = 3; while (i) i = i - 1; return i; }", 0},
        TestCase{"int f(int p) { int i = 3; int n = 1; while (i) { i = i - 1; n = n + 2; } return n; }", 7},
        TestCase{"int f(int p) { int n = 1; int i = 4; for (; i; i = i - 1) n = n + 1; return n; }", 5},
        TestCase{"int f(int p) { int n = 1; int i; for (i = 4; i; i = i - 1) n = n + 1; return n; }", 5},
        TestCase{"int f(int p) { int n = 1; int i = 4; for (; i; ) { i = i - 1; n = n + 1; } return n; }", 5},
        TestCase{"int f(int p) { int n = 1; for (;;) { n = n + 1; break; } return n; }", 2},
        TestCase{"int f(int p) { int n = 1; int i = 2; for (i = 3;;i = i - 1) { if (i - 1) continue; break; } return i; }", 1},
        TestCase{"int f(int p) { int n = 1; for (int i = 3; i; i = i - 1) n = n + 1; return n; }", 4},
        TestCase{"int f(int p) { int n = 1; for (int i = 2; i; i = i - 1) { int j = 5; n = n + j; } for (int i = 2; i; i = i - 1) n = n + 1; return n; }", 13},
        TestCase{"int f(int p) { int n = 1; for (int i = 3; i; i = i - 1) { if (i - 2) continue; break; } int k = 4; return n + k; }", 5},
        TestCase{"int f(int p) { int n = 1; while (int i = 3; i) { i = i - 1; n = n + 1; } return n; }", 4},
        TestCase{"int f(int p) { int n = 1; int i = 2; while (i = 3; i) { i = i - 1; n = n + 1; } return n + i; }", 4},
        TestCase{"int f(int p) { int n = 1; while (int i = 2; i) { int j = 5; i = i - 1; n = n + j; } while (int i = 1; i) { i = i - 1; n = n + 1; } return n; }", 12},
        TestCase{"int f(int p) { int n = 1; while (int i = 3; i) { if (i - 2) { i = i - 1; continue; } break; } int k = 4; return n + k; }", 5},
        TestCase{"int f(int p) { int i = 5; do { i = i - 1; } while (i); return i; }", 0},
        TestCase{"int f(int p) { int i = 3; int n = 1; do { i = i - 1; n = n + 1; } while (i); return n; }", 4},
        TestCase{"int f(int p) { int i = 5; int n = 1; while (i) { i = i - 1; if (i - 2) continue; n = 10; break; } return n + i; }", 12},
        TestCase{"int f(int p) { int a; int b; a = b = 7; return a + b; }", 14},
    }) {
        SCOPED_TRACE(test.source);
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(test.source));
        auto prog = compiler.generate_code();
        ASSERT_NE(prog, nullptr);
        lpcvm::Execution entry;
        ASSERT_TRUE(prog->lookup_method("f", &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(SValue(int32_t{99}));
        stack.push(SValue(int32_t{0}));
        EXPECT_EQ(entry.execute(control, stack, 1), 1);
        ASSERT_EQ(stack.size(), 2);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 99);
        ASSERT_TRUE(std::holds_alternative<uint32_t>(stack.top()));
        EXPECT_EQ(std::get<uint32_t>(stack.top()), test.expected);
    }
}

TEST(LpcCompilerTest, ForInitVariableScope) {
    LpcCompiler compiler;
    EXPECT_FALSE(compiler.parse("int f() { for (int i = 1; i; i = i - 1) {} return i; }"));
    EXPECT_FALSE(compiler.parse("int f() { while (int i = 1; i) { break; } return i; }"));
    EXPECT_TRUE(compiler.parse("int f() { int i = 1; for (int j = 1; j; j = j - 1) {} return i; }"));
}

TEST(LpcCompilerTest, DestructUpdatesLvaluesAndRemovesObjects) {
    struct Case { const char* body; };
    for (const auto& test : {
        Case{"destruct obj; return ({obj, alias, 1});"},
        Case{"global = obj; destruct global; return ({global, alias, 1});"},
        Case{"mixed a = ({obj}); int i = 0; destruct a[i++]; return ({a[0], alias, i});"},
        Case{"mixed m = ([0: obj]); int i = 0; destruct m[i++]; return ({m[0], alias, i});"},
        Case{"mixed a = ({({obj})}); int i = 0; destruct a[0][i++]; return ({a[0][0], alias, i});"}
    }) {
        SCOPED_TRACE(test.body);
        auto caller = std::make_shared<ManagedRuntime>();
        LpcCompiler compiler;
        compiler.use_fabric(caller);
        ASSERT_TRUE(compiler.parse(std::string("mixed global; mixed f(mixed obj) { mixed alias = obj; ") +
                                   test.body + " }"));
        auto program = compiler.generate_code();
        ASSERT_NE(program, nullptr);
        auto owner = std::make_shared<ManagedRuntime>();
        auto handle = LpcObject::create(owner, "target", std::make_shared<ObjectClass>());
        auto retained = handle.lock();
        ASSERT_TRUE(retained);
        lpcvm::Execution code(caller);
        ASSERT_TRUE(program->lookup_method("f", &code));
        auto receiver = lpcvm::create_shared<LpcObject>(caller, program);
        code.with_object(receiver);
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(int32_t{123});
        stack.push(handle);
        ASSERT_EQ(code.execute(control, stack, 1), 1);
        ASSERT_EQ(stack.size(), 2u);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 123);
        auto result = std::get<LpcArrayRef>(stack.top());
        ASSERT_EQ(result->size(), 3u);
        EXPECT_TRUE(std::holds_alternative<std::monostate>((*result)[0].value));
        ASSERT_TRUE(std::holds_alternative<lpcvm::ObjectHandle>((*result)[1].value));
        EXPECT_FALSE(std::get<lpcvm::ObjectHandle>((*result)[1].value).expired());
        std::visit([](const auto& value) {
            if constexpr (std::is_arithmetic_v<std::decay_t<decltype(value)>>)
                EXPECT_EQ(value, 1);
            else
                ADD_FAILURE() << "Expected numeric result";
        }, (*result)[2].value);
        EXPECT_FALSE(owner->find_object("target"));
        retained.reset();
        EXPECT_TRUE(handle.expired());
        EXPECT_TRUE(std::get<lpcvm::ObjectHandle>((*result)[1].value).expired());
        EXPECT_TRUE(control.empty());
    }
}

TEST(LpcCompilerTest, DestructRejectsInvalidLvalues) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse("mixed f() { destruct self; return 0; }"));
    EXPECT_EQ(compiler.generate_code(), nullptr);
}

TEST(LpcCompilerTest, DestructFailurePreservesTarget) {
    struct RejectingRuntime : ManagedRuntime {
        void destruct_object(lpcvm::ObjectHandle) override {
            throw std::runtime_error("Destruction rejected");
        }
    };
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        mixed f(mixed obj) {
            mixed a = ({obj});
            mixed error = catch { destruct a[0]; };
            return ({a[0], error});
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto owner = std::make_shared<RejectingRuntime>();
    auto handle = LpcObject::create(owner, "target", std::make_shared<ObjectClass>());
    for (const SValue& value : {SValue(handle), SValue(int32_t{42})}) {
        lpcvm::Execution code(std::make_shared<ManagedRuntime>());
        ASSERT_TRUE(program->lookup_method("f", &code));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(value);
        ASSERT_EQ(code.execute(control, stack, 1), 1);
        auto result = std::get<LpcArrayRef>(stack.top());
        EXPECT_EQ(lpcvm::compare_svalues((*result)[0].value, value), 0);
        EXPECT_TRUE(std::holds_alternative<LpcMappingRef>((*result)[1].value));
        EXPECT_TRUE(owner->find_object("target"));
    }
}

TEST(LpcCompilerTest, ArrayElementAssignments) {
    struct Case { const char* body; int expected; };
    for (const auto& test : {
        Case{"mixed a = ({1, 2}); a[0] = 7; return a[0] + a[1];", 9},
        Case{"mixed a = ({1}); return a[0] = 9;", 9},
        Case{"mixed a = ({1}); mixed b = a; b[0] = 7; return a[0];", 7},
        Case{"mixed a = ({1}); a[0] += (a[0] = 3); return a[0];", 6},
        Case{"mixed a = ({9}); a[0] -= 2; return a[0];", 7},
        Case{"mixed a = ({9}); a[0] *= 2; return a[0];", 18},
        Case{"mixed a = ({9}); a[0] /= 2; return a[0];", 4},
        Case{"mixed a = ({9}); a[0] %= 2; return a[0];", 1},
        Case{"mixed a = ({9}); a[0] &= 3; return a[0];", 1},
        Case{"mixed a = ({9}); a[0] |= 3; return a[0];", 11},
        Case{"mixed a = ({9}); a[0] ^= 3; return a[0];", 10},
        Case{"mixed a = ({9}); a[0] <<= 2; return a[0];", 36},
        Case{"mixed a = ({9}); a[0] >>= 2; return a[0];", 2},
        Case{"mixed a = ({9}); int b = a[0]++; return b * 100 + a[0];", 910},
        Case{"mixed a = ({9}); int b = ++a[0]; return b * 100 + a[0];", 1010},
        Case{"mixed a = ({9}); int b = a[0]--; return b * 100 + a[0];", 908},
        Case{"mixed a = ({9}); int b = --a[0]; return b * 100 + a[0];", 808},
        Case{"mixed a = ({1, 2}); int i = 0; a[i++] += 4; return i * 10 + a[0];", 15},
        Case{"mixed a = ({1, 2}); int i = 0; a[i++]++; return i * 10 + a[0];", 12},
        Case{"mixed a = ({1, 2}); int i = 0; a[i] = (i = 1); return a[0] * 10 + a[1];", 11},
        Case{"mixed a = ({1, 2}); int i = 0; a[i] += (i = 1); return a[0] * 10 + a[1];", 13},
        Case{"mixed a = ({({1})}); a[0][0] = 7; return a[0][0];", 7},
        Case{"mixed a = ({1}); mixed b = ({2}); a[0] = b[0] = 8; return a[0] + b[0];", 16},
        Case{"mixed a = ({1}); mixed b = ({2}); mixed old = a; a[0] = (a = b)[0]; return old[0];", 1},
        Case{"mixed a = ({}); return 1;", 1},
    }) {
        SCOPED_TRACE(test.body);
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(std::string("int f() { ") + test.body + " }"));
        auto program = compiler.generate_code();
        lpcvm::Execution code(std::make_shared<ManagedRuntime>());
        ASSERT_TRUE(program->lookup_method("f", &code));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        ASSERT_EQ(code.execute(control, stack), 1);
        ASSERT_EQ(stack.size(), 1u);
        std::visit([&](const auto& value) {
            if constexpr (std::is_arithmetic_v<std::decay_t<decltype(value)>>)
                EXPECT_EQ(value, test.expected);
            else
                ADD_FAILURE() << "Expected numeric result";
        }, stack.top());
    }
}

TEST(LpcCompilerTest, ArrayElementStringsOwnTheirStorage) {
    for (int mode : {0, 1, 2, 3}) {
        SCOPED_TRACE(mode);
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(R"(mixed f() {
            string s = "a" + "b";
            mixed a = ({s, "c" + "d"});
            s = "changed";
            a[0] += "!";
            a[1] = s + "!";
            s = "changed again";
            return a;
        })"));
        lpcvm::CodeGenerationOptions options;
        options.use_local_string_buffer = (mode & 1) != 0;
        options.use_string_accumulator = (mode & 2) != 0;
        auto program = compiler.generate_code(options);
        auto runtime = std::make_shared<ManagedRuntime>();
        lpcvm::Execution code(runtime);
        ASSERT_TRUE(program->lookup_method("f", &code));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push_temp_string("caller");
        ASSERT_EQ(code.execute(control, stack), 1);
        auto array = std::get<LpcArrayRef>(stack.top());
        stack.pop();
        EXPECT_EQ(array.use_count(), 1u);
        EXPECT_EQ(stack.top_string(), "caller");
        stack.push((*array)[0].value);
        EXPECT_EQ(stack.top_string(), "ab!");
        stack.pop();
        stack.push((*array)[1].value);
        EXPECT_EQ(stack.top_string(), "changed!");
    }
}

TEST(LpcCompilerTest, ArrayAssignmentEvaluatesFunctionTargetOnceAfterRhs) {
    auto fabric = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse(R"(
        mixed values;
        int order;
        mixed target() { order = order * 10 + 2; return values; }
        int index() { order = order * 10 + 3; return 0; }
        int rhs() { order = order * 10 + 1; return 4; }
        int f() {
            values = ({5});
            order = 0;
            target()[index()] += rhs();
            return order * 10 + values[0];
        }
    )"));
    auto program = compiler.generate_code();
    lpcvm::Execution code(fabric);
    ASSERT_TRUE(program->lookup_method("f", &code));
    auto receiver = lpcvm::create_shared<LpcObject>(code.fabric_, program);
    code.with_object(receiver);
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    ASSERT_EQ(code.execute(control, stack), 1);
    ASSERT_EQ(stack.size(), 1u);
    std::visit([](const auto& value) {
        if constexpr (std::is_arithmetic_v<std::decay_t<decltype(value)>>)
            EXPECT_EQ(value, 1239);
        else
            ADD_FAILURE() << "Expected numeric result";
    }, stack.top());
}

TEST(LpcCompilerTest, MappingElementAssignments) {
    struct Case { const char* body; int expected; };
    for (const auto& test : {
        Case{"mixed a = ([0: 1, 1: 2]); a[0] = 7; return a[0] + a[1];", 9},
        Case{"mixed a = ([0: 1]); return a[0] = 9;", 9},
        Case{"mixed a = ([0: 1]); mixed b = a; b[0] = 7; return a[0];", 7},
        Case{"mixed a = ([0: 1]); a[0] += (a[0] = 3); return a[0];", 6},
        Case{"mixed a = ([0: 9]); a[0] -= 2; return a[0];", 7},
        Case{"mixed a = ([0: 9]); a[0] *= 2; return a[0];", 18},
        Case{"mixed a = ([0: 9]); a[0] /= 2; return a[0];", 4},
        Case{"mixed a = ([0: 9]); a[0] %= 2; return a[0];", 1},
        Case{"mixed a = ([0: 9]); a[0] &= 3; return a[0];", 1},
        Case{"mixed a = ([0: 9]); a[0] |= 3; return a[0];", 11},
        Case{"mixed a = ([0: 9]); a[0] ^= 3; return a[0];", 10},
        Case{"mixed a = ([0: 9]); a[0] <<= 2; return a[0];", 36},
        Case{"mixed a = ([0: 9]); a[0] >>= 2; return a[0];", 2},
        Case{"mixed a = ([0: 9]); int b = a[0]++; return b * 100 + a[0];", 910},
        Case{"mixed a = ([0: 9]); int b = ++a[0]; return b * 100 + a[0];", 1010},
        Case{"mixed a = ([0: 9]); int b = a[0]--; return b * 100 + a[0];", 908},
        Case{"mixed a = ([0: 9]); int b = --a[0]; return b * 100 + a[0];", 808},
        Case{"mixed a = ([0: 1, 1: 2]); int i = 0; a[i++] += 4; return i * 10 + a[0];", 15},
        Case{"mixed a = ([0: 1, 1: 2]); int i = 0; a[i++]++; return i * 10 + a[0];", 12},
        Case{"mixed a = ([0: 1, 1: 2]); int i = 0; a[i] = (i = 1); return a[0] * 10 + a[1];", 11},
        Case{"mixed a = ([0: 1, 1: 2]); int i = 0; a[i] += (i = 1); return a[0] * 10 + a[1];", 13},
        Case{"mixed a = ([0: ([0: 1])]); a[0][0] = 7; return a[0][0];", 7},
        Case{"mixed a = ([0: 1]); mixed b = ([0: 2]); a[0] = b[0] = 8; return a[0] + b[0];", 16},
        Case{"mixed a = ([0: 1]); mixed b = ([0: 2]); mixed old = a; a[0] = (a = b)[0]; return old[0];", 1},
        Case{"mixed a = ([]); return 1;", 1},
    }) {
        SCOPED_TRACE(test.body);
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(std::string("int f() { ") + test.body + " }"));
        auto program = compiler.generate_code();
        lpcvm::Execution code(std::make_shared<ManagedRuntime>());
        ASSERT_TRUE(program->lookup_method("f", &code));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        ASSERT_EQ(code.execute(control, stack), 1);
        ASSERT_EQ(stack.size(), 1u);
        std::visit([&](const auto& value) {
            if constexpr (std::is_arithmetic_v<std::decay_t<decltype(value)>>)
                EXPECT_EQ(value, test.expected);
            else
                ADD_FAILURE() << "Expected numeric result";
        }, stack.top());
    }
}


TEST(LpcCompilerTest, MappingStringIndexesOwnStorage) {
    for (int mode : {0, 1, 2, 3}) {
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(R"(mapping f() {
            mapping m = ([]);
            string key = "a" + "b";
            string value = "c" + "d";
            m[key] = value;
            key = "changed";
            value = "changed";
            m["a" + "b"] += "!";
            m["result"] = m["a" + "b"];
            return m;
        })"));
        lpcvm::CodeGenerationOptions options;
        options.use_local_string_buffer = (mode & 1) != 0;
        options.use_string_accumulator = (mode & 2) != 0;
        auto program = compiler.generate_code(options);
        auto runtime = std::make_shared<ManagedRuntime>();
        lpcvm::Execution code(runtime);
        ASSERT_TRUE(program->lookup_method("f", &code));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push_temp_string("caller");
        ASSERT_EQ(code.execute(control, stack), 1);
        auto mapping = std::get<LpcMappingRef>(stack.pop());
        EXPECT_EQ(stack.top_string(), "caller");
        EXPECT_EQ(mapping->size(), 2u);
        for (auto key : {"ab", "result"}) {
            auto* entry = mapping->find({runtime->make_shared_string(key)});
            ASSERT_NE(entry, nullptr);
            ASSERT_TRUE(std::holds_alternative<LpcStringRef>(entry->value));
            EXPECT_EQ(std::get<LpcStringRef>(entry->value)->view(), "cd!");
        }
    }
}

TEST(LpcCompilerTest, MappingAssignmentEvaluatesFunctionTargetOnceAfterRhs) {
    auto fabric = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse(R"(
        mixed values;
        int order;
        mixed target() { order = order * 10 + 2; return values; }
        int index() { order = order * 10 + 3; return 0; }
        int rhs() { order = order * 10 + 1; return 4; }
        int f() {
            values = ([0: 5]);
            order = 0;
            target()[index()] += rhs();
            return order * 10 + values[0];
        }
    )"));
    auto program = compiler.generate_code();
    lpcvm::Execution code(fabric);
    ASSERT_TRUE(program->lookup_method("f", &code));
    auto receiver = lpcvm::create_shared<LpcObject>(code.fabric_, program);
    code.with_object(receiver);
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    ASSERT_EQ(code.execute(control, stack), 1);
    ASSERT_EQ(stack.size(), 1u);
    std::visit([](const auto& value) {
        if constexpr (std::is_arithmetic_v<std::decay_t<decltype(value)>>)
            EXPECT_EQ(value, 1239);
        else
            ADD_FAILURE() << "Expected numeric result";
    }, stack.top());
}

TEST_F(InheritanceTest, QualifiedCallReferencesAreNotExportedToChildren) {
    ASSERT_TRUE(compile("A", "int f() { return 7; }"));
    auto middle = compile("B", R"(
        private inherit "A" => Parent;
        int run() { return Parent.f(); }
    )");
    ASSERT_TRUE(middle);
    auto child = compile("D", R"(
        inherit "B";
        int f() { return 99; }
        int dynamic() { return self->f(); }
    )");
    ASSERT_TRUE(child);
    EXPECT_FALSE(middle->lookup_method("f", nullptr));
    EXPECT_FALSE(middle->lookup_method("Parent.f", nullptr));
    EXPECT_FALSE(child->lookup_method("Parent.f", nullptr));
    EXPECT_EQ(call("D", "run"), 7);
    EXPECT_EQ(call("D", "dynamic"), 99);
    LpcCompiler invalid;
    invalid.use_fabric(fabric);
    ASSERT_TRUE(invalid.parse("inherit \"B\"; int bad() { return f(); }"));
    EXPECT_EQ(invalid.generate_code(), nullptr);
}

TEST(LpcCatchTest, SuccessfulExpressionsAndBlocksProduceZero) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        int expression() { int x = 1; return (catch (x = 9)) + x; }
        int block() { int x = 1; int result = catch { x = 7; }; return result + x; }
        int nested() { return catch (catch (42)); }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    for (const auto& [name, expected] : {std::pair{"expression", 9}, {"block", 7}, {"nested", 0}}) {
        SCOPED_TRACE(name);
        lpcvm::Execution entry;
        ASSERT_TRUE(program->lookup_method(name, &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        stack.push(int32_t{123});
        ASSERT_EQ(entry.execute(control, stack), 1);
        ASSERT_EQ(stack.size(), 2u);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 123);
        if (expected == 0) {
            ASSERT_TRUE(std::holds_alternative<int32_t>(stack[1]));
            EXPECT_EQ(std::get<int32_t>(stack[1]), 0);
        } else {
            ASSERT_TRUE(std::holds_alternative<int64_t>(stack[1]));
            EXPECT_EQ(std::get<int64_t>(stack[1]), expected);
        }
        EXPECT_TRUE(control.empty());
    }
}

TEST(LpcCatchTest, NestedDeclarationsPreserveEnclosingType) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        int run() {
            int result = catch { int inner = catch { string temporary; }; string other; }, next = 0;
            return result || next;
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    lpcvm::Execution entry; // integer assignments must work without a string buffer fabric
    ASSERT_TRUE(program->lookup_method("run", &entry));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    ASSERT_EQ(entry.execute(control, stack), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 0);
}

TEST(LpcCatchTest, BlockLocalsAndJumpsPreservePendingOperands) {
    for (const auto* body : {
        "return 10 + catch { int x = 7; };",
        "return 10 + catch { while (1) { 20 + catch { break; }; } };",
        "int i = 0; return 10 + catch { while (i++ < 8) { 20 + catch { continue; }; } };",
        "return 10 + catch { switch (1) { case 1: 20 + catch { break; }; } };",
        "return first(10, catch { int x = 7; int y = x + 1; });",
        "return (({10, catch { int x = 7; 1 / 0; }}))[0];",
        "mixed a = ({0}); a[catch { int x = 7; }] = 10; return a[0];",
        "return (([1: 10, 2: catch { int x = 7; }]))[1];",
        "catch { int x = 7; }; int later; return later ? 1 : 10;",
        "return 10 + catch { for (int i = 0; i < 3; i++) { 20 + catch { continue; }; } };",
        "int i = 0; return 10 + catch { while (i++ < 1) int x = 7; };",
        "return 10 + catch { string s = \"a\"; s = s + \"b\"; };",
        "int n = 0; return 4 + catch { foreach (int v in ({1, 2, 3})) n += v; } + n;",
        "int n = 1; int r = 3 + catch { int x = 6; n += x; }; return r + n;",
        "return 10 + catch { while (1) { first(3, catch { int x = 7; 20 + catch { break; }; }); } };"
    }) {
        SCOPED_TRACE(body);
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(std::string("int first(int a, mixed b) { return a; } int run() { ")
            + body + " }")) << compiler.messages().back().text;
        auto program = compiler.generate_code();
        ASSERT_NE(program, nullptr);
        lpcvm::Execution entry(std::make_shared<ManagedRuntime>());
        ASSERT_TRUE(program->lookup_method("run", &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        ASSERT_EQ(entry.execute(control, stack), 1);
        ASSERT_EQ(stack.size(), 1u);
        std::visit([](const auto& value) {
            if constexpr (std::is_integral_v<std::decay_t<decltype(value)>>)
                EXPECT_EQ(value, 10);
            else
                ADD_FAILURE() << "Expected an integer result";
        }, stack.top());
    }
}

TEST(LpcCatchTest, CatchesNestedFailureAndPreservesCallerStack) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        int fail() { return 1 / 0; }
        mixed entry(int x) { if (x) return catch (fail()); return 42; }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto fabric = std::make_shared<ManagedRuntime>();
    lpcvm::Execution entry(fabric);
    ASSERT_TRUE(program->lookup_method("entry", &entry));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    stack.push(int32_t{123});
    stack.push(int32_t{1});
    ASSERT_EQ(entry.execute(control, stack, 1), 1);
    ASSERT_EQ(stack.size(), 2u);
    EXPECT_EQ(std::get<int32_t>(stack[0]), 123);
    ASSERT_TRUE(std::holds_alternative<LpcMappingRef>(stack.top()));
    auto mapping = std::get<LpcMappingRef>(stack.top());
    ASSERT_TRUE(mapping);
    const auto message = mapping->find({fabric->make_shared_string("message")});
    ASSERT_NE(message, nullptr);
    ASSERT_TRUE(std::holds_alternative<LpcStringRef>(message->value));
    EXPECT_NE(std::get<LpcStringRef>(message->value)->view().find("Division by zero"), std::string_view::npos);
    const auto function = mapping->find({fabric->make_shared_string("function")});
    ASSERT_NE(function, nullptr);
    EXPECT_EQ(std::get<LpcStringRef>(function->value)->view(), "fail");
    EXPECT_TRUE(control.empty());
    stack.pop();
    stack.push(int32_t{0});
    ASSERT_EQ(entry.execute(control, stack, 1), 1);
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 42u);
}

TEST(LpcCatchTest, NestedContextsAndControlFlowUnwind) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse(R"(
        int fail() { return 1 / 0; }
        mixed inner() { return catch { catch (fail()); }; }
        mixed outer() { return catch { catch (1); fail(); }; }
        int leave_break() { while (1) { catch { break; }; } return fail(); }
        int leave_continue() { int n = 0; while (n < 1) { n++; catch { continue; }; } return fail(); }
        int leave_return() { catch { return 5; }; return 6; }
        int caller() { leave_return(); return fail(); }
        mixed block() { int n = 3; mixed e = catch { int x = 4; n = 7; fail(); }; return ({n, e}); }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto fabric = std::make_shared<ManagedRuntime>();
    for (const auto* name : {"inner", "outer", "leave_break", "leave_continue", "leave_return", "caller", "block"}) {
        SCOPED_TRACE(name);
        lpcvm::Execution entry(fabric);
        ASSERT_TRUE(program->lookup_method(name, &entry));
        lpcvm::ReturnStack control;
        lpcvm::DataStack stack;
        std::string_view which(name);
        if (which == "leave_break" || which == "leave_continue" || which == "caller") {
            EXPECT_THROW(entry.execute(control, stack), std::runtime_error);
        } else {
            ASSERT_EQ(entry.execute(control, stack), 1);
            EXPECT_TRUE(control.empty());
            if (which == "inner") EXPECT_EQ(std::get<int32_t>(stack.top()), 0);
            if (which == "outer") EXPECT_TRUE(std::holds_alternative<LpcMappingRef>(stack.top()));
            if (which == "leave_return") EXPECT_EQ(std::get<uint32_t>(stack.top()), 5u);
            if (which == "block") {
                auto array = std::get<LpcArrayRef>(stack.top());
                EXPECT_EQ(std::get<uint32_t>((*array)[0].value), 7u);
                EXPECT_TRUE(std::holds_alternative<LpcMappingRef>((*array)[1].value));
            }
        }
    }
}

TEST(LpcCatchTest, RemoteFailureRestoresCallerAndPreexistingFrames) {
    auto fabric = std::make_shared<ManagedRuntime>();
    LpcCompiler callee_compiler;
    callee_compiler.use_fabric(fabric);
    callee_compiler.set_filename("callee.lpc");
    ASSERT_TRUE(callee_compiler.parse("int fail() { return 1 / 0; }"));
    auto callee_program = callee_compiler.generate_code();
    ASSERT_NE(callee_program, nullptr);
    lpcvm::ObjectRef target = lpcvm::create_shared<LpcObject>(fabric, callee_program);
    LpcCompiler caller_compiler;
    ASSERT_TRUE(caller_compiler.parse("mixed run(object target) { return catch (target->fail()); }"));
    auto caller_program = caller_compiler.generate_code();
    ASSERT_NE(caller_program, nullptr);
    lpcvm::Execution entry(fabric);
    ASSERT_TRUE(caller_program->lookup_method("run", &entry));
    lpcvm::ReturnStack control;
    control.push(nullptr, 7, 0, 0, nullptr, nullptr, {});
    lpcvm::DataStack stack;
    stack.push(target);
    ASSERT_EQ(entry.execute(control, stack, 1), 1);
    ASSERT_EQ(control.size(), 1u);
    EXPECT_EQ(control.top().fp, 7u);
    ASSERT_TRUE(std::holds_alternative<LpcMappingRef>(stack.top()));
    auto mapping = std::get<LpcMappingRef>(stack.top());
    auto file = mapping->find({fabric->make_shared_string("file")});
    ASSERT_NE(file, nullptr);
    EXPECT_EQ(std::get<LpcStringRef>(file->value)->view(), "callee.lpc");
}

TEST(LpcCatchTest, FailureWithoutBoundFabricProducesAnOwningMapping) {
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse("mixed run() { return catch (1 / 0); }"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    lpcvm::Execution entry;
    ASSERT_TRUE(program->lookup_method("run", &entry));
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    ASSERT_EQ(entry.execute(control, stack), 1);
    ASSERT_TRUE(std::holds_alternative<LpcMappingRef>(stack.top()));
    auto mapping = std::get<LpcMappingRef>(stack.top());
    ASSERT_TRUE(mapping);
    ManagedRuntime lookup;
    auto message = mapping->find({lookup.make_shared_string("message")});
    ASSERT_NE(message, nullptr);
    EXPECT_NE(std::get<LpcStringRef>(message->value)->view().find("Division by zero"), std::string_view::npos);
}
