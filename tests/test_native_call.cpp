// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "config.hpp"
#include "fabric_apply.hpp"
#include "lpc_compiler.hpp"
#include "native_module.hpp"
#include "object_class.hpp"
#include "vm_exception.hpp"
#include "vm_executor.hpp"
#include "vm_opcodes.hpp"
#include <gtest/gtest.h>

namespace {
class TestModule : public NativeModule {
public:
    TestModule(std::shared_ptr<ManagedRuntime> fabric, std::string name, int32_t value)
        : NativeModule(fabric), name_(std::move(name)), value_(value) {
        SymbolSignature signature{};
        signature.b.is_function = 1;
        signature.b.data_type = T_INT;
        add_method("value", signature, TestModule::value);
        add_method("replace", signature, replace);
        add_method("nothing", signature, nothing);
        add_method("bad_result", signature, bad_result);
        signature.b.num_formal_params = 2;
        add_method("add", signature, add);
        signature.b.num_formal_params = 1;
        add_method("echo", signature, echo);
        add_method("drop", signature, drop);
        add_method("grow_array", signature, grow_array);
        add_method("shrink_array", signature, shrink_array);
        add_method("mutate_mapping", signature, mutate_mapping);
        signature.b.is_vararg = 1;
        add_method("options", signature, options);
        finalize_methods();
    }
    std::string_view name() const override { return name_; }
private:
    std::string name_;
    int32_t value_;
    static int value(NativeModule* self, lpcvm::DataStack* stack, lpcvm::ReturnStack*, int) {
        stack->push(static_cast<TestModule*>(self)->value_);
        return 1;
    }
    static int nothing(NativeModule*, lpcvm::DataStack*, lpcvm::ReturnStack*, int) { return 0; }
    static int bad_result(NativeModule*, lpcvm::DataStack*, lpcvm::ReturnStack*, int) { return 1; }
    static int drop(NativeModule* self, lpcvm::DataStack* stack, lpcvm::ReturnStack*, int) {
        const auto handle = std::get<lpcvm::ObjectHandle>(stack->top());
        self->retain_fabric()->destruct_object(handle);
        stack->pop();
        stack->push(int32_t{handle.expired() ? 0 : 1});
        return 1;
    }
    static int grow_array(NativeModule*, lpcvm::DataStack* stack, lpcvm::ReturnStack*, int) {
        auto array = std::get<LpcArrayRef>(stack->top());
        array->resize(4);
        (*array)[2].value = int32_t{3};
        (*array)[3].value = int32_t{4};
        stack->pop();
        return 0;
    }
    static int shrink_array(NativeModule*, lpcvm::DataStack* stack, lpcvm::ReturnStack*, int) {
        std::get<LpcArrayRef>(stack->top())->resize(3);
        stack->pop();
        return 0;
    }
    static int mutate_mapping(NativeModule*, lpcvm::DataStack* stack, lpcvm::ReturnStack*, int) {
        auto mapping = std::get<LpcMappingRef>(stack->top());
        mapping->erase({int32_t{0}});
        mapping->erase({uint32_t{1}});
        mapping->find_or_insert({int32_t{0}}).value = int32_t{50};
        mapping->find_or_insert({uint32_t{4}}).value = int32_t{5};
        stack->pop();
        return 0;
    }
    static int echo(NativeModule*, lpcvm::DataStack*, lpcvm::ReturnStack*, int) { return 1; }
    static int add(NativeModule*, lpcvm::DataStack* stack, lpcvm::ReturnStack*, int n) {
        const auto integer = [](const SValue& value) {
            if (const auto* number = std::get_if<uint32_t>(&value)) return static_cast<int32_t>(*number);
            if (const auto* number = std::get_if<int32_t>(&value)) return *number;
            return int32_t{0}; // absent arguments are padded with void
        };
        const auto sum = integer((*stack)[stack->size() - n]) + integer(stack->top());
        stack->pop_n(n);
        stack->push(sum);
        return 1;
    }
    static int options(NativeModule*, lpcvm::DataStack* stack, lpcvm::ReturnStack*, int n) {
        const auto count = std::get<LpcMappingRef>(stack->top())->size();
        stack->pop_n(n);
        stack->push(static_cast<int32_t>(count));
        return 1;
    }
    static int replace(NativeModule* self, lpcvm::DataStack* stack, lpcvm::ReturnStack*, int) {
        auto* module = static_cast<TestModule*>(self);
        auto fabric = module->retain_fabric();
        fabric->emplace_object(lpcvm::create_shared<TestModule>(fabric, module->name_, 99));
        // The acquired old module must stay alive even after its registration is replaced.
        stack->push(module->value_);
        return 1;
    }
};

class NativeThing : public lpcvm::Object {
public:
    NativeThing(std::shared_ptr<ManagedRuntime> fabric, std::string name, int32_t value)
        : Object(std::move(fabric)), name_(std::move(name)), value_(value) {}
    std::string_view name() const override { return name_; }
    int call_method(void* identity, lpcvm::DataStack* stack, lpcvm::ReturnStack*,
                    int count, bool has_keywords) override {
        const auto fabric = retain_fabric();
        const auto create_name = fabric->make_shared_string("create");
        const auto value_name = fabric->make_shared_string("value");
        const auto flag_name = fabric->make_shared_string("flag");
        const auto void_name = fabric->make_shared_string("nothing");
        if (identity == &*create_name) {
            if (count < (has_keywords ? 1 : 0))
                throw std::runtime_error("Invalid create argument count");
            const auto positional = static_cast<std::size_t>(count - (has_keywords ? 1 : 0));
            if (positional > 1)
                throw std::runtime_error("Too many create arguments");
            std::optional<int32_t> created_value;
            if (positional == 1) {
                if (const auto* number = std::get_if<int32_t>(&(*stack)[stack->size() - count]))
                    created_value = *number;
                else if (const auto* number = std::get_if<uint32_t>(&(*stack)[stack->size() - count]))
                    created_value = static_cast<int32_t>(*number);
                else
                    throw std::runtime_error("Widget value must be an integer");
            }
            if (has_keywords) {
                const auto* mapping = std::get_if<LpcMappingRef>(&stack->top());
                if (!mapping || !*mapping || (*mapping)->size() != 1)
                    throw std::runtime_error("Invalid widget create keywords");
                const auto* named_value = (*mapping)->find({value_name});
                if (!named_value || created_value)
                    throw std::runtime_error("Unknown or duplicate widget initializer");
                if (const auto* number = std::get_if<int32_t>(&named_value->value))
                    created_value = *number;
                else if (const auto* number = std::get_if<uint32_t>(&named_value->value))
                    created_value = static_cast<int32_t>(*number);
                else
                    throw std::runtime_error("Widget value must be an integer");
            }
            if (created_value)
                value_ = *created_value;
            stack->pop_n(static_cast<std::size_t>(count));
            return 0;
        }
        if (identity == &*value_name && count == 0) {
            stack->push(value_);
            return 1;
        }
        if (identity == &*flag_name) {
            stack->pop_n(count);
            stack->push(int32_t{has_keywords ? 1 : 0});
            return 1;
        }
        if (identity == &*void_name && count == 0)
            return 0;
        return -1;
    }
private:
    std::string name_;
    int32_t value_;
};

class PrototypePackage : public NativeModule {
public:
    explicit PrototypePackage(std::shared_ptr<ManagedRuntime> fabric) : NativeModule(std::move(fabric)) {
        add_prototype("Widget", create_widget);
        add_prototype("Broken", broken);
        finalize_methods();
    }
    std::string_view name() const override { return "native-package"; }
private:
    uint32_t sequence_ = 0;
    static int create_widget(NativeModule* module, lpcvm::DataStack* stack,
                             lpcvm::ReturnStack*) {
        auto* package = static_cast<PrototypePackage*>(module);
        auto fabric = package->retain_fabric();
        auto name = std::string("native-widget#") + std::to_string(++package->sequence_);
        auto handle = fabric->emplace_object(lpcvm::create_shared<NativeThing>(fabric, name, 0));
        try {
            stack->push(handle);
        } catch (...) {
            fabric->destruct_object(handle);
            throw;
        }
        return 1;
    }
    static int broken(NativeModule*, lpcvm::DataStack*, lpcvm::ReturnStack*) { return 1; }
};

class SqlQueryResult : public NativeModule {
public:
    SqlQueryResult(std::shared_ptr<ManagedRuntime> fabric, std::string name)
        : NativeModule(fabric), name_(std::move(name)),
          has_rows_name_(fabric->make_shared_string("has_rows")) {
        initialize_status_storage(1);
        SymbolSignature create_signature{};
        create_signature.b.is_function = 1;
        create_signature.b.is_public = 1;
        create_signature.b.data_type = T_VOID;
        create_signature.b.num_formal_params = 1;
        add_method("create", create_signature, create);
        finalize_methods();
    }

    std::string_view name() const override { return name_; }

protected:
    std::optional<std::size_t> resolve_status(void* identity) const override {
        if (identity_matches(identity, has_rows_name_))
            return 0;
        return std::nullopt;
    }

private:
    std::string name_;
    LpcStringRef has_rows_name_;

    static int create(NativeModule* module, lpcvm::DataStack* stack, lpcvm::ReturnStack*, int count) {
        if (count != 1)
            throw std::runtime_error("SQL query result requires a row count");
        const auto* signed_row_count = std::get_if<int32_t>(&stack->top());
        const auto* unsigned_row_count = std::get_if<uint32_t>(&stack->top());
        if (!signed_row_count && !unsigned_row_count)
            throw std::runtime_error("SQL query result row count must be an integer");
        const bool has_rows = signed_row_count ? *signed_row_count > 0 : *unsigned_row_count > 0;
        static_cast<SqlQueryResult*>(module)->set_status_at(0, has_rows);
        stack->pop();
        return 0;
    }
};

class SqlModule : public NativeModule {
public:
    explicit SqlModule(std::shared_ptr<ManagedRuntime> fabric) : NativeModule(std::move(fabric)) {
        add_prototype("QueryResult", create_query_result);
        finalize_methods();
    }

    std::string_view name() const override { return "sql"; }

private:
    uint32_t sequence_ = 0;

    static int create_query_result(NativeModule* module, lpcvm::DataStack* stack,
                                   lpcvm::ReturnStack*) {
        auto* sql = static_cast<SqlModule*>(module);
        auto fabric = sql->retain_fabric();
        const auto name = std::string("native://sql/query-result/") + std::to_string(++sql->sequence_);
        const auto handle = fabric->emplace_object(
            lpcvm::create_shared<SqlQueryResult>(fabric, name));
        try {
            stack->push(handle);
        } catch (...) {
            fabric->destruct_object(handle);
            throw;
        }
        return 1;
    }
};

class NativeCallTest : public testing::Test {
protected:
    std::shared_ptr<ManagedRuntime> fabric = std::make_shared<ManagedRuntime>();
    void SetUp() override {
        fabric->emplace_object(lpcvm::create_shared<TestModule>(fabric, "test", 7));
        fabric->emplace_object(lpcvm::create_shared<TestModule>(fabric, "other", 20));
    }
    SValue run(const std::string& source) {
        // Deliberately compile in a separate fabric to verify method-name re-interning.
        LpcCompiler compiler;
        if (!compiler.parse(source)) throw std::runtime_error(compiler.messages().back().text);
        auto program = compiler.generate_code();
        if (!program) throw std::runtime_error(compiler.messages().back().text);
        lpcvm::Execution code(fabric);
        if (!program->lookup_method("main", &code)) throw std::runtime_error("Missing main");
        lpcvm::DataStack stack;
        lpcvm::ReturnStack control;
        stack.push(int32_t{1234}); // caller data must survive arguments and result cleanup
        EXPECT_EQ(code.execute(control, stack), 1);
        EXPECT_EQ(stack.size(), 2u);
        EXPECT_EQ(std::get<int32_t>(stack[0]), 1234);
        EXPECT_TRUE(control.empty());
        if (std::holds_alternative<TemporaryString>(stack.top()))
            return fabric->make_shared_string(stack.top_string());
        return stack.top();
    }
};
}

TEST_F(NativeCallTest, ForeachTracksLiveContainerMutations) {
    auto result = run(R"(
        mount ("test" => Test);
        int main() {
            mixed a = ({1, 2});
            mapping m = ([0: 1, 1: 2, 2: 3, 3: 4]);
            int sum = 0;
            using (Test) {
                foreach (int v in a) {
                    sum += v;
                    if (v == 1) ::grow_array(a);
                    if (v == 2) ::shrink_array(a);
                }
                foreach (int k, int v in m) {
                    sum += v;
                    if (k == 0) ::mutate_mapping(m);
                }
            }
            return sum;
        }
    )");
    std::visit([](const auto& value) {
        if constexpr (std::is_arithmetic_v<std::decay_t<decltype(value)>>)
            EXPECT_EQ(value, 19);
        else
            ADD_FAILURE() << "Expected numeric result";
    }, result);
}

TEST_F(NativeCallTest, StatusQueriesUseRuntimeModuleAndObjectState) {
    class StatusModule : public NativeModule {
    public:
        StatusModule(std::shared_ptr<ManagedRuntime> fabric, bool ready)
            : NativeModule(fabric), ready_name_(fabric->make_shared_string("ready")) {
            initialize_status_storage(1);
            set_status_at(0, ready);
            finalize_methods();
        }
        std::string_view name() const override { return "statuses"; }
    protected:
        std::optional<std::size_t> resolve_status(void* identity) const override {
            return identity_matches(identity, ready_name_)
                ? std::optional<std::size_t>(0) : std::nullopt;
        }
    private:
        LpcStringRef ready_name_;
    };
    fabric->emplace_object(lpcvm::create_shared<StatusModule>(fabric, true));
    auto result = run(R"(
        int main() {
            mount ("statuses" => M);
            return M::ready;
        }
    )");
    EXPECT_EQ(std::get<int32_t>(result), 1);
    EXPECT_THROW(run(R"(
        int main() {
            mount ("statuses" => M);
            return M::missing;
        }
    )"), std::runtime_error);
    fabric->emplace_object(lpcvm::create_shared<StatusModule>(fabric, false));
    result = run(R"(
        int main() {
            mount ("statuses" => M);
            return M::ready;
        }
    )");
    EXPECT_EQ(std::get<int32_t>(result), 0);
    result = run(R"(
        int main() {
            mount ("test" => M);
            return M::value();
        }
    )");
    EXPECT_EQ(std::get<int32_t>(result), 7);
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse(R"(
        mount ("statuses" => M);
        int main() { return M::ready; }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    lpcvm::Execution entry(fabric);
    ASSERT_TRUE(program->lookup_method("main", &entry));
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ(entry.execute(control, stack), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 0);
    fabric->emplace_object(lpcvm::create_shared<StatusModule>(fabric, true));
    stack.pop();
    ASSERT_EQ(entry.execute(control, stack), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 0);
    EXPECT_THROW(run(R"(
        int main() { mount ("absent" => M); return M::ready; }
    )"), std::runtime_error);
}

TEST_F(NativeCallTest, StatusInitializerSupportsCatchLocalsAndMounts) {
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse(R"(
        public status caught = catch {
            int local = 0;
            mount ("test" => M);
            local = M::value();
            if (local) 1 / 0;
        };
    )"));
    EXPECT_EQ(compiler.get_globals()->lookup("local"), nullptr);
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto object = lpcvm::create_shared<LpcObject>(fabric, program);
    auto caught = fabric->make_shared_string("caught");
    EXPECT_EQ(object->query_status(&*caught), true);
}

TEST_F(NativeCallTest, VariableInitializerSupportsCatchLocalsAndMounts) {
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse(R"(
        mixed caught = catch {
            int local = 0;
            mount ("test" => M);
            local = M::value();
            if (local) 1 / 0;
        };
        int after = 17;
    )"));
    EXPECT_EQ(compiler.get_globals()->lookup("local"), nullptr);
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto object = lpcvm::create_shared<LpcObject>(fabric, program);
    EXPECT_TRUE(std::holds_alternative<LpcMappingRef>(object->variable_at(0).value));
    EXPECT_EQ(std::get<uint32_t>(object->variable_at(1).value), 17u);
}

TEST_F(NativeCallTest, CallsRegisteredModuleThroughDynamicLocalMount) {
    EXPECT_EQ(std::get<int32_t>(run(R"(
        int main() {
            string prefix = "te";
            mount (prefix + "st" => Module);
            return Module::add(19, Module::value());
        }
    )")), 26);
}

TEST_F(NativeCallTest, NativePackageClonesCallableVmObjects) {
    auto package = lpcvm::create_shared<PrototypePackage>(fabric);
    fabric->emplace_object(package);
    const auto widget = fabric->make_shared_string("Widget");
    const auto missing = fabric->make_shared_string("missing");
    EXPECT_EQ(package->query_member(&*widget), lpcvm::Object::Prototype);
    EXPECT_EQ(package->query_member(&*missing), lpcvm::Object::NotSupported);
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    stack.push(int32_t{123});
    EXPECT_EQ(package->clone_prototype(&*missing, &stack, &control), -1);
    EXPECT_EQ(stack.size(), 1u);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 123);
    EXPECT_TRUE(control.empty());

    EXPECT_EQ(std::get<int32_t>(run(R"(
        int main() {
            mount ("native-package" => Package);
            object first = new(Package::Widget){ 7 };
            object second;
            using (Package) second = new(::Widget){ value = 9 };
            if (first->nothing()) return 0;
            using (first) { return ->value() + second->value() + first->flag(x = 1)
                + first->flag(([])); }
        }
    )")), 17);
    EXPECT_THROW(run(R"(
        int main() { mount ("native-package" => P); return new(P::missing); }
    )"), std::runtime_error);
    EXPECT_THROW(run(R"(
        int main() { mount ("native-package" => P); return new(P::Broken); }
    )"), std::runtime_error);
    EXPECT_THROW(run(R"(
        int main() { mount ("native-package" => P); return new(P::Widget){ wrong = 1 }; }
    )"), std::runtime_error);
    EXPECT_THROW(run(R"(
        int main() { mount ("native-package" => P); object a = new(P::Widget); return a->missing(); }
    )"), std::runtime_error);
}

TEST_F(NativeCallTest, NativePrototypeReturnsModuleWithReadableStatus) {
    fabric->emplace_object(lpcvm::create_shared<SqlModule>(fabric));
    const auto result = run(R"(
        int main() {
            mount ("sql" => Sql);
            object with_rows = new(Sql::QueryResult){ 1 };
            object without_rows = new(Sql::QueryResult){ 0 };
            return with_rows->has_rows * 10 + without_rows->has_rows;
        }
    )");
    std::visit([](const auto& value) {
        if constexpr (std::is_arithmetic_v<std::decay_t<decltype(value)>>)
            EXPECT_EQ(value, 10);
        else
            ADD_FAILURE() << "Expected numeric result";
    }, result);
}

TEST(ObjectIdentityTest, IdentityMatchesInternedNames) {
    class TestObject : public lpcvm::Object {
    public:
        using Object::identity_matches;
    };
    class TestLpcObject : public LpcObject {
    public:
        using LpcObject::identity_matches;
    };
    auto fabric = std::make_shared<ManagedRuntime>();
    auto other_fabric = std::make_shared<ManagedRuntime>();
    auto name = fabric->make_shared_string("ready");
    auto same_name = fabric->make_shared_string("ready");
    auto other_name = fabric->make_shared_string("missing");
    auto foreign_name = other_fabric->make_shared_string("ready");
    LpcStringRef empty;

    EXPECT_TRUE(TestObject::identity_matches(&*same_name, name));
    EXPECT_TRUE(TestLpcObject::identity_matches(&*same_name, name));
    EXPECT_FALSE(TestObject::identity_matches(&*other_name, name));
    EXPECT_FALSE(TestObject::identity_matches(&*foreign_name, name));
    EXPECT_FALSE(TestObject::identity_matches(nullptr, name));
    EXPECT_FALSE(TestObject::identity_matches(&*name, empty));
    EXPECT_FALSE(TestObject::identity_matches(nullptr, empty));
}

TEST(NativePrototypeTest, PrototypeAndMethodNamesMustBeDistinct) {
    auto fabric = std::make_shared<ManagedRuntime>();
    auto factory = [](NativeModule*, lpcvm::DataStack*, lpcvm::ReturnStack*) { return 0; };
    auto method = [](NativeModule*, lpcvm::DataStack*, lpcvm::ReturnStack*, int) { return 0; };
    NativeModule duplicate(fabric);
    duplicate.add_prototype("same", factory);
    duplicate.add_prototype("same", factory);
    EXPECT_THROW(duplicate.finalize_methods(), std::invalid_argument);
    NativeModule conflict(fabric);
    SymbolSignature signature{};
    conflict.add_method("same", signature, method);
    conflict.add_prototype("same", factory);
    EXPECT_THROW(conflict.finalize_methods(), std::invalid_argument);
}

TEST(NativePrototypeTest, RegisteredCallbacksCannotReportInvalidResults) {
    auto fabric = std::make_shared<ManagedRuntime>();
    auto invalid_method = [](NativeModule*, lpcvm::DataStack*, lpcvm::ReturnStack*, int) { return -1; };
    auto invalid_factory = [](NativeModule*, lpcvm::DataStack*, lpcvm::ReturnStack*) { return 1; };
    NativeModule module(fabric);
    SymbolSignature signature{};
    module.add_method("method", signature, invalid_method);
    module.add_prototype("prototype", invalid_factory);
    module.finalize_methods();
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    auto method = fabric->make_shared_string("method");
    auto prototype = fabric->make_shared_string("prototype");
    EXPECT_THROW(module.call_method(&*method, &stack, &control, 0), std::runtime_error);
    EXPECT_THROW(module.clone_prototype(&*prototype, &stack, &control), std::runtime_error);
}

TEST_F(NativeCallTest, GlobalNativePackageAndNativeVarargMapping) {
    auto package = lpcvm::create_shared<PrototypePackage>(fabric);
    fabric->emplace_object(package);
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse(R"(
        mount ("native-package" => Package);
        object make() { return new(Package::Widget){ value = 12 }; }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    lpcvm::Execution code(fabric);
    ASSERT_TRUE(program->lookup_method("make", &code));
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ(code.execute(control, stack), 1);
    auto clone = std::get<lpcvm::ObjectHandle>(stack.top()).lock();
    ASSERT_TRUE(clone);
    auto method = fabric->make_shared_string("value");
    stack.pop();
    ASSERT_EQ((*clone)->call_method(&*method, &stack, &control, 0), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 12);

    auto other_fabric = std::make_shared<ManagedRuntime>();
    lpcvm::Execution cross_fabric(other_fabric);
    ASSERT_TRUE(program->lookup_method("make", &cross_fabric));
    lpcvm::DataStack cross_stack;
    lpcvm::ReturnStack cross_control;
    ASSERT_EQ(cross_fabric.execute(cross_control, cross_stack), 1);
    auto cross_clone = std::get<lpcvm::ObjectHandle>(cross_stack.top()).lock();
    ASSERT_TRUE(cross_clone);
    EXPECT_EQ((*cross_clone)->retain_fabric(), fabric);

    EXPECT_EQ(std::get<int32_t>(run(R"(
        int main() {
            mount ("test" => Module);
            return Module::options((["a": 1, "b": 2]));
        }
    )")), 1);
}

TEST_F(NativeCallTest, InheritanceAndMountUsingContextsNestAndUnwind) {
    LpcCompiler parent;
    parent.use_fabric(fabric);
    ASSERT_TRUE(parent.parse("int value() { return 3; }"));
    auto base = parent.generate_code();
    ASSERT_NE(base, nullptr);
    LpcObject::create(fabric, "base", base);
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse(R"(
        inherit "base" => Base;
        mount ("test" => Module);
        int helper() { using (Module) return ::value(); }
        int main() {
            int result = 0;
            using (Module) {
                using (Base) {
                    result += .value();
                    using (Module) { result += ::value(); }
                    result += .value() + helper();
                    for (int i = 0; i < 3; i++) {
                        using (Module) {
                            using (Base) {
                                if (i == 0) continue;
                                result += .value();
                                break;
                            }
                        }
                    }
                }
                result += ::value();
            }
            using (Base) return result + .value();
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr) << compiler.messages().back().text;
    lpcvm::Execution execution(fabric);
    ASSERT_TRUE(program->lookup_method("main", &execution));
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    EXPECT_EQ(execution.execute(control, stack), 1);
    ASSERT_EQ(stack.size(), 1u);
    EXPECT_EQ(std::get<int64_t>(stack.top()), 33);
    EXPECT_TRUE(control.empty());
}

TEST_F(NativeCallTest, UsingMountAliasHoldsModuleAndRoutesContextCalls) {
    const auto original = fabric->find_object("test");
    EXPECT_EQ(std::get<int32_t>(run(R"(
        int main() {
            mount ("test" => Module);
            using (Module) {
                return ::replace() + ::value();
            }
        }
    )")), 14);
    EXPECT_TRUE(original.expired());
}

TEST_F(NativeCallTest, UsingMountAliasReleasesModuleOnExecutionError) {
    const auto original = fabric->find_object("test");
    EXPECT_THROW(run(R"(
        int main() {
            mount ("test" => Module);
            using (Module) {
                ::replace();
                return ::missing();
            }
        }
    )"), std::runtime_error);
    EXPECT_TRUE(original.expired());
}

TEST_F(NativeCallTest, UsingGlobalMountAliasLoadsClassOwnedModule) {
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse(R"(
        mount ("test" => Module);
        int main() {
            using (Module) {
                return ::value();
            }
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    lpcvm::Execution code(fabric);
    ASSERT_TRUE(program->lookup_method("main", &code));
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ(code.execute(control, stack), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 7);
    EXPECT_TRUE(control.empty());
}

TEST_F(NativeCallTest, UsingContextDoesNotFallBackToGlobalMounts) {
    class LimitedModule : public NativeModule {
    public:
        using NativeModule::NativeModule;
        std::string_view name() const override { return "limited"; }
    };
    auto source = fabric->find_object("test").lock()->dynamic_pointer_cast<NativeModule>();
    auto limited = lpcvm::create_shared<LimitedModule>(fabric);
    limited->import_method(source, "nothing");
    limited->finalize_methods();
    fabric->emplace_object(limited);

    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse(R"(
        mount ("test");
        int main() {
            mount ("limited" => Module);
            using (Module) {
                return ::value();
            }
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto* implicit = dynamic_cast<NativeModule*>(&*std::get<lpcvm::ObjectRef>(program->get_global_mount(0)));
    ASSERT_NE(implicit, nullptr);
    EXPECT_TRUE(implicit->export_methods().empty());

    lpcvm::Execution code(fabric);
    ASSERT_TRUE(program->lookup_method("main", &code));
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    EXPECT_THROW(code.execute(control, stack), std::runtime_error);
}

TEST_F(NativeCallTest, UsingContextsAreNestedAndNotInheritedByCalledFunctions) {
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse(R"(
        mount ("other");
        int helper() { return ::value(); }
        int main() {
            int result = 0;
            mount ("test" => Outer, "other" => Inner);
            using (Outer) {
                result = ::value();
                using (Inner) {
                    result += ::value();
                }
                result += ::value();
                result += helper();
            }
            return result;
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    lpcvm::Execution code(fabric);
    ASSERT_TRUE(program->lookup_method("main", &code));
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ(code.execute(control, stack), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 54);
    EXPECT_TRUE(control.empty());
}

TEST_F(NativeCallTest, BreakAndContinueExitUsingContexts) {
    EXPECT_EQ(std::get<int32_t>(run(R"(
        int main() {
            int count = 0;
            int result = 0;
            mount ("test" => Module);
            while (count < 2) {
                using (Module) {
                    result += ::value();
                    count++;
                    if (count == 1) continue;
                    break;
                }
            }
            return result;
        }
    )")), 14);
}

TEST_F(NativeCallTest, SwitchBreakAndContinueExitUsingContexts) {
    EXPECT_EQ(std::get<int32_t>(run(R"(
        int main() {
            int count = 0;
            int result = 0;
            mount ("test" => Module);
            while (count < 2) {
                count++;
                switch (count) {
                    case 1:
                        using (Module) { result += ::value(); continue; }
                    default:
                        using (Module) { result += ::value(); break; }
                }
                using (Module) { result += ::value(); }
            }
            return result;
        }
    )")), 21);
}

TEST_F(NativeCallTest, UnaliasedGlobalMountImportsOnlyReferencedMethodsIntoSlotZero) {
    std::shared_ptr<ObjectClass> program;
    {
        LpcCompiler compiler;
        compiler.use_fabric(fabric);
        ASSERT_TRUE(compiler.parse(R"(
            mount ("other" => Other);
            int leaf() { return ::value(); }
            int main() {
                return ::add(leaf(), ::value()) + Other::value() + ::options(10, label = 42);
            }
            mount ("test");
        )"));
        program = compiler.generate_code();
        ASSERT_NE(program, nullptr);
    }
    ASSERT_EQ(program->num_mounts(), 2u);
    auto* implicit = dynamic_cast<NativeModule*>(&*std::get<lpcvm::ObjectRef>(program->get_global_mount(0)));
    ASSERT_NE(implicit, nullptr);
    const auto exported = implicit->export_methods();
    ASSERT_EQ(exported.size(), 3u);
    for (const auto& entry : exported)
        EXPECT_TRUE(entry.name->view() == "value" || entry.name->view() == "add" ||
                    entry.name->view() == "options");
    const auto original = fabric->find_object("test");
    fabric->destruct_object(original);
    EXPECT_FALSE(original.expired());
    // The class owns its imports, independently of execution-fabric registrations.
    auto execution_fabric = std::make_shared<ManagedRuntime>();
    lpcvm::Execution code(execution_fabric);
    ASSERT_TRUE(program->lookup_method("main", &code));
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ(code.execute(control, stack), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 36);
    EXPECT_TRUE(control.empty());
    program.reset();
    EXPECT_TRUE(original.expired());
}

TEST_F(NativeCallTest, UnaliasedGlobalMountRejectsMissingAndAmbiguousMethods) {
    for (const auto& [source, diagnostic] : std::vector<std::pair<std::string, std::string>>{
        {"int main() { return ::value(); }", "value"},
        {"mount (\"test\"); int main() { return ::missing(); }", "missing"},
        {"mount (\"test\", \"other\"); int main() { return ::value(); }", "aliased mount"},
        {"mount (\"missing\");", "not found"},
        {"mount (\"test\") {}", "do not support a body"}
    }) {
        SCOPED_TRACE(source);
        const auto before = fabric->find_object("test").use_count();
        LpcCompiler compiler;
        compiler.use_fabric(fabric);
        ASSERT_TRUE(compiler.parse(source));
        EXPECT_EQ(compiler.generate_code(), nullptr);
        ASSERT_FALSE(compiler.messages().empty());
        EXPECT_NE(compiler.messages().back().text.find(diagnostic), std::string::npos);
        EXPECT_EQ(fabric->find_object("test").use_count(), before);
    }
}

TEST_F(NativeCallTest, UnreferencedGlobalMountsDoNotImportOrRetainMethods) {
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    const auto before = fabric->find_object("test").use_count();
    ASSERT_TRUE(compiler.parse("mount (\"test\", \"other\"); int main() { return 1; }"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto* implicit = dynamic_cast<NativeModule*>(&*std::get<lpcvm::ObjectRef>(program->get_global_mount(0)));
    ASSERT_NE(implicit, nullptr);
    EXPECT_TRUE(implicit->export_methods().empty());
    EXPECT_EQ(fabric->find_object("test").use_count(), before);
    // Each generation and parse starts with a fresh import set.
    ASSERT_NE(compiler.generate_code(), nullptr);
    ASSERT_TRUE(compiler.parse("int main() { return ::value(); }"));
    EXPECT_EQ(compiler.generate_code(), nullptr);
}

TEST_F(NativeCallTest, UnaliasedGlobalMountSearchesPastModulesWithoutTheMethod) {
    auto extra = lpcvm::create_shared<TestModule>(fabric, "extra", 99);
    // An earlier mount with no matching export must not prevent resolution.
    class NamedModule : public NativeModule {
    public:
        using NativeModule::NativeModule;
        std::string_view name() const override { return "limited"; }
    };
    auto limited = lpcvm::create_shared<NamedModule>(fabric);
    limited->import_method(extra, "nothing");
    limited->finalize_methods();
    fabric->emplace_object(limited);
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse("mount (\"limited\", \"test\"); int main() { return ::value(); }"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto* implicit = dynamic_cast<NativeModule*>(&*std::get<lpcvm::ObjectRef>(program->get_global_mount(0)));
    ASSERT_NE(implicit, nullptr);
    ASSERT_EQ(implicit->export_methods().size(), 1u);
    EXPECT_EQ(implicit->export_methods()[0].name->view(), "value");
}

TEST_F(NativeCallTest, ImportedMethodsRetainSourceAndRelayAcrossFabricsAndImports) {
    class DirectCallModule : public TestModule {
    public:
        using TestModule::TestModule;
        int call_method(void*, lpcvm::DataStack*, lpcvm::ReturnStack*, int, bool) override {
            throw std::logic_error("Imported calls must use the resolved native function pointer");
        }
    };
    auto source_fabric = std::make_shared<ManagedRuntime>();
    auto source = lpcvm::create_shared<DirectCallModule>(source_fabric, "source", 42);
    lpcvm::ObjectHandle handle(source);
    auto intermediate = lpcvm::create_shared<NativeModule>(fabric);
    for (const auto& method : source->export_methods())
        intermediate->import_method(source, method.name->view());
    intermediate->finalize_methods();
    NativeModule destination(fabric);
    destination.import_method(intermediate, "value");
    destination.import_method(intermediate, "add");
    destination.import_method(intermediate, "options");
    destination.finalize_methods();
    source = {};
    intermediate = {};
    EXPECT_FALSE(handle.expired());
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    const auto call = [&](const char* name, int count) {
        auto identity = fabric->make_shared_string(name);
        return destination.call_method(std::addressof(*identity), &stack, &control, count);
    };
    ASSERT_EQ(call("value", 0), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 42);
    stack.pop();
    stack.push(int32_t{5});
    ASSERT_EQ(call("add", 1), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 5);
    stack.pop();
    stack.push(int32_t{10});
    stack.push(int32_t{20});
    ASSERT_EQ(call("options", 2), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 2);
    stack.pop();
    source_fabric.reset();
    EXPECT_THROW(call("value", 0), std::runtime_error);
    EXPECT_TRUE(stack.empty());
}

TEST_F(NativeCallTest, ExportsSignaturesAndRejectsInvalidImports) {
    auto source = lpcvm::create_shared<TestModule>(fabric, "source", 42);
    const auto exported = source->export_methods();
    ASSERT_EQ(exported.size(), 11u);
    const auto add = std::find_if(exported.begin(), exported.end(), [](const auto& entry) {
        return entry.name->view() == "add";
    });
    ASSERT_NE(add, exported.end());
    EXPECT_EQ(add->signature.b.num_formal_params, 2u);
    auto destination = lpcvm::create_shared<NativeModule>(fabric);
    EXPECT_THROW(destination->export_methods(), std::logic_error);
    EXPECT_THROW(destination->import_method({}, "value"), std::invalid_argument);
    EXPECT_THROW(destination->import_method(destination, "value"), std::invalid_argument);
    EXPECT_THROW(destination->import_method(source, "missing"), std::invalid_argument);
    auto unfinished = lpcvm::create_shared<NativeModule>(fabric);
    EXPECT_THROW(destination->import_method(unfinished, "value"), std::logic_error);
    destination->import_method(source, "value");
    destination->finalize_methods();
    EXPECT_THROW(destination->import_method(source, "add"), std::logic_error);
    // A back edge into an already finalized source cannot be added.
    EXPECT_THROW(source->import_method(destination, "value"), std::logic_error);
}

TEST_F(NativeCallTest, ImportedAndLocalMethodsShareOneNamespace) {
    auto source = lpcvm::create_shared<TestModule>(fabric, "source", 42);
    const auto local = +[](NativeModule*, lpcvm::DataStack*, lpcvm::ReturnStack*, int) { return 0; };
    NativeModule destination(fabric);
    destination.add_method("local", {}, local);
    destination.import_method(source, "value");
    destination.finalize_methods();
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    auto identity = fabric->make_shared_string("local");
    EXPECT_EQ(destination.call_method(std::addressof(*identity), &stack, &control, 0), 0);
    for (bool imported_duplicate : {false, true}) {
        NativeModule duplicate(fabric);
        if (imported_duplicate)
            duplicate.import_method(source, "value");
        else
            duplicate.add_method("value", {}, local);
        try {
            duplicate.import_method(source, "value");
            FAIL() << "Duplicate import should fail immediately";
        } catch (const std::invalid_argument& error) {
            const std::string message = error.what();
            EXPECT_NE(message.find("value"), std::string::npos);
            EXPECT_NE(message.find("aliased mount"), std::string::npos);
        }
        // A rejected import must leave the existing table usable.
        EXPECT_NO_THROW(duplicate.finalize_methods());
        EXPECT_EQ(duplicate.export_methods().size(), 1u);
    }
    NativeModule duplicate(fabric);
    duplicate.import_method(source, "value");
    duplicate.add_method("value", {}, local);
    EXPECT_THROW(duplicate.finalize_methods(), std::invalid_argument);
}

TEST_F(NativeCallTest, GlobalMountsRetainCompileTimeObjectsAcrossCallsAndReplacement) {
    auto original = fabric->find_object("test");
    auto execution_fabric = std::make_shared<ManagedRuntime>();
    execution_fabric->emplace_object(lpcvm::create_shared<TestModule>(execution_fabric, "other", 20));
    std::shared_ptr<ObjectClass> program;
    {
        LpcCompiler compiler;
        compiler.use_fabric(fabric);
        ASSERT_TRUE(compiler.parse(R"(
            #define PREFIX "te"
            mount (PREFIX + "st" => Global, "other" => Second);
            int leaf() { return Global::value() + Second::value(); }
            int main() {
                mount ("other" => Local);
                return Global::replace() + leaf() + Global::value() + Local::value();
            }
        )"));
        program = compiler.generate_code();
        ASSERT_NE(program, nullptr) << compiler.messages().back().text;
    }
    ASSERT_EQ(program->num_mounts(), 3u);
    EXPECT_EQ(lpcvm::ObjectHandle(std::get<lpcvm::ObjectRef>(program->get_global_mount(1))), original);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(program->get_global_mount(0)));
    lpcvm::Execution code(execution_fabric);
    ASSERT_TRUE(program->lookup_method("main", &code));
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ(code.execute(control, stack), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 61);
    EXPECT_FALSE(original.expired());
    fabric->destruct_object(fabric->find_object("test"));
    EXPECT_FALSE(original.expired());
    stack.pop();
    ASSERT_EQ(code.execute(control, stack), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 61);
    stack.pop();
    program.reset();
    EXPECT_TRUE(original.expired());
}

TEST_F(NativeCallTest, ClassCopiesPreserveNativeAndDeferredGlobalMounts) {
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse(R"(
        mount ("test" => Native, "late" => Deferred);
        int main() { return Native::value() + Deferred::value(); }
    )"));
    auto original = compiler.generate_code();
    ASSERT_NE(original, nullptr);
    auto copy = std::make_shared<ObjectClass>(*original);
    auto assigned = std::make_shared<ObjectClass>();
    *assigned = *original;
    original.reset();

    fabric->emplace_object(lpcvm::create_shared<TestModule>(fabric, "test", 91));
    fabric->emplace_object(lpcvm::create_shared<TestModule>(fabric, "late", 23));
    for (const auto& program : {copy, assigned}) {
        lpcvm::Execution code(fabric);
        ASSERT_TRUE(program->lookup_method("main", &code));
        lpcvm::DataStack stack;
        lpcvm::ReturnStack control;
        ASSERT_EQ(code.execute(control, stack), 1);
        EXPECT_EQ(std::get<int32_t>(stack.top()), 30);
    }

    fabric->emplace_object(lpcvm::create_shared<TestModule>(fabric, "late", 31));
    lpcvm::Execution code(fabric);
    ASSERT_TRUE(assigned->lookup_method("main", &code));
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ(code.execute(control, stack), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 38);
}

TEST_F(NativeCallTest, GlobalMountDefersMissingLpcModulesUntilCall) {
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse("mount (\"missing\" => Module); int main() { return Module::value(); }"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    lpcvm::Execution code(fabric);
    ASSERT_TRUE(program->lookup_method("main", &code));
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    EXPECT_THROW(code.execute(control, stack), std::runtime_error);
}

TEST_F(NativeCallTest, FailedGlobalMountCompilationReleasesEarlierBindings) {
    const auto original = fabric->find_object("test");
    const auto initial_count = original.use_count();
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse("mount (\"test\" => First, \"\" => Second);"));
    EXPECT_EQ(compiler.generate_code(), nullptr);
    EXPECT_EQ(original.use_count(), initial_count);
    ASSERT_TRUE(compiler.parse("mount (\"test\" => First) { First::nothing(); }"));
    EXPECT_EQ(compiler.generate_code(), nullptr);
    EXPECT_NE(compiler.messages().back().text.find("do not support a body"), std::string::npos);
}

TEST_F(NativeCallTest, GlobalMountCallRequiresTheModulesFabricToRemainAlive) {
    std::shared_ptr<ObjectClass> program;
    lpcvm::ObjectHandle module;
    lpcvm::Execution code(fabric);
    {
        auto module_fabric = std::make_shared<ManagedRuntime>();
        module = module_fabric->emplace_object(lpcvm::create_shared<TestModule>(module_fabric, "module", 3));
        LpcCompiler compiler;
        compiler.use_fabric(module_fabric);
        ASSERT_TRUE(compiler.parse("mount (\"module\" => Module); int main() { return Module::value(); }"));
        program = compiler.generate_code();
        ASSERT_NE(program, nullptr);
        ASSERT_TRUE(program->lookup_method("main", &code));
    }
    ASSERT_FALSE(module.expired());
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    EXPECT_THROW(code.execute(control, stack), std::runtime_error);
}

TEST_F(NativeCallTest, BindingDoesNotAcquireAndEachCallFindsCurrentRegistration) {
    EXPECT_EQ(std::get<int32_t>(run(R"(
        int main() {
            mount ("missing-but-never-called" => Unused);
            mount ("test" => Module) { Module::nothing(); }
            return Module::replace() + Module::value();
        }
    )")), 106);
}

TEST_F(NativeCallTest, LexicalOverlaysAndRecursiveFramesKeepTheirOwnBindings) {
    EXPECT_EQ(std::get<int32_t>(run(R"(
        int recurse(int n) {
            mount ("test" => Outer);
            if (n) {
                mount ("other" => Inner);
                return Inner::value() + recurse(n - 1) + Outer::value();
            }
            return Outer::value();
        }
        int main() {
            int result = 0;
            { mount ("test" => First); result = First::value(); }
            { mount ("other" => Second); result += Second::value(); }
            return result + recurse(2);
        }
    )")), 88);
}

TEST_F(NativeCallTest, AdjustsArgumentsAndRepresentsVoidAsAnExpressionValue) {
    EXPECT_EQ(std::get<int32_t>(run(R"(
        int main() {
            mount ("test" => Module);
            Module::nothing();
            return Module::add(5) + Module::add(1, 2, 100) + Module::options(10, label = 42);
        }
    )")), 10);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(run(R"(
        mixed main() { mount ("test" => Module); return Module::nothing(); }
    )")));
}

TEST_F(NativeCallTest, PreservesTemporaryStringResultsAcrossCallCleanup) {
    const auto result = run(R"(
        string main() {
            string part = "t";
            mount ("test" => Module);
            return Module::echo(part + "est");
        }
    )");
    EXPECT_EQ(std::get<LpcStringRef>(result)->view(), "test");
}

TEST_F(NativeCallTest, RejectsMissingResourcesMethodsAndInvalidNativeResults) {
    for (const char* source : {
        "int main() { mount (\"missing\" => M); return M::value(); }",
        "int main() { mount (\"test\" => M); return M::missing(); }",
        "int main() { mount (\"test\" => M); return M::bad_result(); }",
        "int main() { mount (42 => M); return M::value(); }",
        "int main() { mount (\"\" => M); return M::value(); }",
        "int main() { if (0) mount (\"test\" => M); return M::value(); }"
    }) {
        SCOPED_TRACE(source);
        EXPECT_THROW(run(source), std::runtime_error);
    }
    LpcObject::create(fabric, "lpc", std::make_shared<ObjectClass>());
    EXPECT_THROW(run("int main() { mount (\"lpc\" => M); return M::value(); }"), std::runtime_error);
}

TEST_F(NativeCallTest, ValidatesNativeCallAndMountOperands) {
    for (const auto& bytes : std::vector<std::vector<uint8_t>>{
        {F_CALL_MODULE}, {F_CALL_MODULE, 0}, {F_CALL_MODULE, 2},
        {F_BIND_MOUNT}, {F_BIND_MOUNT, 0}, {F_LOAD_MOUNT}, {F_LOAD_MOUNT, 0},
        {F_LOAD_GLOBAL_MOUNT}, {F_LOAD_GLOBAL_MOUNT, 0},
        {F_ENTER_USING}, {F_ENTER_USING, 1}, {F_EXIT_USING}, {F_EXIT_USING, 0},
        {F_LOAD_USING}, {F_LOAD_USING, 0}
    }) {
        lpcvm::Execution code(bytes.data(), bytes.size());
        code.fabric_ = fabric;
        lpcvm::DataStack stack;
        lpcvm::ReturnStack control;
        EXPECT_THROW(code.execute(control, stack), std::exception);
    }
    LpcCompiler compiler;
    ASSERT_TRUE(compiler.parse("void main() {}"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    for (const uint8_t slot : {uint8_t{0}, uint8_t{1}}) {
        const uint8_t bytes[] = {F_LOAD_GLOBAL_MOUNT, slot};
        lpcvm::Execution code(bytes, sizeof(bytes), program.get());
        lpcvm::DataStack stack;
        lpcvm::ReturnStack control;
        EXPECT_THROW(code.execute(control, stack), std::exception);
    }
}

TEST(FabricApplyTest, DefaultInternsRequest) {
    ManagedRuntime fabric;
    LpcStringRef result;
    const std::string request("a\0b", 3);
    EXPECT_EQ(lpcvm::apply_resource_mount(fabric, result, request, "", {}), LPCVM_APPLY_SUCCESS);
    EXPECT_EQ(result, fabric.make_shared_string(request));
}

TEST(FabricApplyTest, ObjectStatusUsesReceiverIdentityWithoutMasterPolicy) {
    class StatusObject : public lpcvm::Object {
    public:
        explicit StatusObject(const std::shared_ptr<ManagedRuntime>& fabric)
            : Object(fabric), ready(fabric->make_shared_string("ready")) {
            initialize_status_storage(1);
            set_status_at(0, true);
        }
        LpcStringRef ready;
    protected:
        std::optional<std::size_t> resolve_status(void* identity) const override {
            return identity == &*ready ? std::optional<std::size_t>(0) : std::nullopt;
        }
    };
    auto receiver = std::make_shared<ManagedRuntime>();
    auto sender = std::make_shared<ManagedRuntime>();
    auto object = lpcvm::create_shared<StatusObject>(receiver);
    receiver->set_master(lpcvm::create_shared<lpcvm::Object>(receiver));
    auto ready = sender->make_shared_string("ready");
    auto missing = sender->make_shared_string("missing");
    ASSERT_FALSE(ready == object->ready);

    bool value = false;
    EXPECT_EQ(lpcvm::apply_object_status(value, object, &*ready), LPCVM_APPLY_SUCCESS);
    EXPECT_TRUE(value);
    EXPECT_EQ(lpcvm::apply_object_status(value, object, &*missing), LPCVM_APPLY_SUCCESS);
    EXPECT_FALSE(value);
    value = true;
    EXPECT_EQ(lpcvm::apply_object_status(value, object, nullptr), LPCVM_APPLY_SUCCESS);
    EXPECT_FALSE(value);
    EXPECT_EQ(lpcvm::detail::apply_object_status(value, object, 0), LPCVM_APPLY_SUCCESS);
    EXPECT_TRUE(value);
    EXPECT_EQ(lpcvm::detail::apply_object_status(value, object, std::nullopt), LPCVM_APPLY_SUCCESS);
    EXPECT_FALSE(value);
    EXPECT_THROW(lpcvm::detail::apply_object_status(value, object, 1), std::out_of_range);
    EXPECT_THROW(lpcvm::apply_object_status(value, {}, &*ready), std::invalid_argument);

    receiver.reset();
    value = true;
    EXPECT_THROW(lpcvm::apply_object_status(value, object, &*ready), std::runtime_error);
    EXPECT_FALSE(value);
}

TEST(FabricApplyTest, ObjectStatusRespectsLpcVisibility) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse("public status visible = 1; status hidden = 1;"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto object = lpcvm::create_shared<LpcObject>(runtime, program);
    auto visible = runtime->make_shared_string("visible");
    auto hidden = runtime->make_shared_string("hidden");
    bool value = false;
    EXPECT_EQ(lpcvm::apply_object_status(value, object, &*visible), LPCVM_APPLY_SUCCESS);
    EXPECT_TRUE(value);
    EXPECT_EQ(lpcvm::apply_object_status(value, object, &*hidden), LPCVM_APPLY_SUCCESS);
    EXPECT_FALSE(value);
}

TEST_F(NativeCallTest, CatchPreservesMountHookFailureLocation) {
    LpcCompiler policy;
    policy.use_fabric(fabric);
    policy.set_filename("policy.lpc");
    ASSERT_TRUE(policy.parse(R"(string resource_mount(string request, string source, object requester) {
    return 1 / 0;
})"));
    auto program = policy.generate_code();
    ASSERT_NE(program, nullptr);
    fabric->set_master(LpcObject::create(fabric, "master", program).lock());

    const auto result = run(R"(mixed main() { return catch { mount ("test" => Module); }; })");
    const auto& error = std::get<LpcMappingRef>(result);
    ASSERT_TRUE(error);
    const auto field = [&](std::string_view key) -> const SValue& {
        const auto* value = error->find({fabric->make_shared_string(key)});
        if (!value)
            throw std::runtime_error("Missing catch field " + std::string(key));
        return value->value;
    };
    EXPECT_EQ(std::get<LpcStringRef>(field("file"))->view(), "policy.lpc");
    EXPECT_EQ(std::get<LpcStringRef>(field("function"))->view(), "resource_mount");
    EXPECT_EQ(std::get<int32_t>(field("line")), 2);
    EXPECT_EQ(std::get<int32_t>(field("column")), 12);
    EXPECT_NE(std::get<LpcStringRef>(field("message"))->view().find("Division by zero"), std::string_view::npos);
}

TEST_F(NativeCallTest, OnlyEscapingExceptionsNotifyMasterAndReporterFailureIsIsolated) {
    LpcCompiler policy;
    policy.use_fabric(fabric);
    policy.set_filename("policy.lpc");
    ASSERT_TRUE(policy.parse(R"(
        int reports;
        mapping last_error;
        object last_party;
        string resource_mount(string request, string source, object requester) {
            return 1 / 0;
        }
        int uncaught_exception(mapping diagnostic, object party) {
            reports = reports + 1;
            last_error = diagnostic;
            last_party = party;
            return 2 / 0;
        }
        int reset() { reports = 0; return reports; }
        int count() { return reports; }
        mapping diagnostic() { return last_error; }
        object party() { return last_party; }
    )"));
    auto program = policy.generate_code();
    ASSERT_TRUE(program);
    auto master = LpcObject::create(fabric, "master", program).lock();
    fabric->set_master(master);
    const auto read = [&](std::string_view name) -> SValue {
        lpcvm::DataStack stack;
        lpcvm::ReturnStack control;
        auto method = fabric->make_shared_string(name);
        EXPECT_EQ((*master)->call_method(&*method, &stack, &control, 0), 1);
        return stack.top();
    };
    const auto count = [&] {
        return std::visit([](const auto& value) -> int {
            if constexpr (std::is_integral_v<std::decay_t<decltype(value)>>)
                return static_cast<int>(value);
            throw std::runtime_error("Expected an integer report count");
        }, read("count"));
    };
    read("reset");
    const auto caught = run(R"(mixed main() { return catch { mount ("test" => Module); }; })");
    EXPECT_EQ(count(), 0);
    try {
        run(R"(int main() { mount ("test" => Module); return 0; })");
        FAIL() << "Expected the original mount failure";
    } catch (const lpcvm::Exception<std::runtime_error>& error) {
        EXPECT_EQ(error.func_name(), "resource_mount");
        EXPECT_EQ(error.party(), master);
    }
    EXPECT_EQ(count(), 1);
    EXPECT_EQ(std::get<lpcvm::ObjectHandle>(read("party")).lock(), master);
    const auto reported = std::get<LpcMappingRef>(read("diagnostic"));
    for (const auto key : {"message", "file", "function", "line", "column"}) {
        auto name = fabric->make_shared_string(key);
        const auto* expected = std::get<LpcMappingRef>(caught)->find({name});
        const auto* actual = reported->find({name});
        ASSERT_TRUE(expected && actual);
        if (std::holds_alternative<int32_t>(expected->value)) {
            EXPECT_EQ(std::get<int32_t>(expected->value), std::get<int32_t>(actual->value));
        } else {
            EXPECT_EQ(std::get<LpcStringRef>(expected->value), std::get<LpcStringRef>(actual->value));
        }
    }
}

TEST_F(NativeCallTest, MasterRemapsGlobalAndLocalMounts) {
    LpcCompiler policy;
    policy.use_fabric(fabric);
    ASSERT_TRUE(policy.parse(R"(
        string resource_mount(string request, string source_file, object requester) { return "te" + request; }
    )"));
    auto policy_program = policy.generate_code();
    ASSERT_NE(policy_program, nullptr);
    fabric->set_master(LpcObject::create(fabric, "master", policy_program).lock());
    LpcStringRef result;
    ASSERT_EQ(lpcvm::apply_resource_mount(*fabric, result, "st", "", {}), LPCVM_APPLY_SUCCESS);
    EXPECT_EQ(result, fabric->make_shared_string("test"));
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse(R"(
        mount ("st" => Global);
        mount ("st");
        int main() {
            mount ("st" => Local);
            return Global::value() + Local::value() + ::value();
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    lpcvm::Execution entry(fabric);
    ASSERT_TRUE(program->lookup_method("main", &entry));
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ(entry.execute(control, stack), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 21);
    fabric->set_master({});
    ASSERT_EQ(lpcvm::apply_resource_mount(*fabric, result, "st", "", {}), LPCVM_APPLY_SUCCESS);
    EXPECT_EQ(result, fabric->make_shared_string("st"));
}

TEST(FabricApplyTest, InstalledMasterDoesNotFallBackOnMissingOrDenyingHook) {
    auto fabric = std::make_shared<ManagedRuntime>();
    for (const auto source : {"int other() { return 0; }",
                              "int resource_mount(string request, string source_file, object requester) { return 0; }"}) {
        LpcCompiler compiler;
        compiler.use_fabric(fabric);
        ASSERT_TRUE(compiler.parse(source));
        auto program = compiler.generate_code();
        ASSERT_NE(program, nullptr);
        fabric->set_master(LpcObject::create(fabric, "master", program).lock());
        auto result = fabric->make_shared_string("stale");
        EXPECT_EQ(lpcvm::apply_resource_mount(*fabric, result, "test", "", {}), LPCVM_APPLY_DENIED);
        EXPECT_FALSE(result);
    }
}

TEST(FabricApplyTest, NativePolicyUsesReceiverFabricAndInternsTemporaryResult) {
    auto fabric = std::make_shared<ManagedRuntime>();
    auto policy_fabric = std::make_shared<ManagedRuntime>();
    auto master = lpcvm::create_shared<NativeModule>(policy_fabric);
    SymbolSignature signature{};
    signature.b.is_function = 1;
    signature.b.num_formal_params = 3;
    signature.b.data_type = T_STRING;
    master->add_method("resource_mount", signature,
        [](NativeModule*, lpcvm::DataStack* stack, lpcvm::ReturnStack*, int n) {
            EXPECT_EQ(n, 3);
            EXPECT_EQ(stack->string_at(0), "requested");
            EXPECT_EQ(stack->string_at(1), "");
            EXPECT_TRUE(std::get<lpcvm::ObjectHandle>(stack->top()).expired());
            stack->pop_n(n);
            stack->push_temp_string("actual");
            return 1;
        });
    master->finalize_methods();
    fabric->set_master(master);
    LpcStringRef result;
    ASSERT_EQ(lpcvm::apply_resource_mount(*fabric, result, "requested", "", {}), LPCVM_APPLY_SUCCESS);
    EXPECT_EQ(result, fabric->make_shared_string("actual"));
}

TEST_F(NativeCallTest, MountPolicyReceivesSourceIdentityAndRequestingObject) {
    auto master = lpcvm::create_shared<NativeModule>(fabric);
    SymbolSignature signature{};
    signature.b.is_function = 1;
    signature.b.num_formal_params = 3;
    signature.b.data_type = T_STRING;
    master->add_method("resource_mount", signature,
        [](NativeModule*, lpcvm::DataStack* stack, lpcvm::ReturnStack*, int n) {
            EXPECT_EQ(n, 3);
            EXPECT_EQ(stack->string_at(1), "/requester.lpc");
            const auto requester = std::get<lpcvm::ObjectHandle>((*stack)[2]).lock();
            if (stack->string_at(0) == "global") {
                EXPECT_FALSE(requester);
            } else {
                EXPECT_EQ(stack->string_at(0), "local");
                EXPECT_TRUE(requester);
                if (requester)
                    EXPECT_EQ((*requester)->name(), "requester#1");
            }
            stack->pop_n(n);
            stack->push_temp_string("test");
            return 1;
        });
    master->finalize_methods();
    fabric->set_master(master);
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    compiler.set_filename("/requester.lpc");
    ASSERT_TRUE(compiler.parse(R"(
        #line 1 "spoofed.lpc"
        mount ("global" => Global);
        int main() {
            mount ("local" => Local);
            return Global::value() + Local::value();
        }
    )"));
    compiler.set_filename("/next-compilation.lpc");
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    EXPECT_EQ(program->source_file(), "/requester.lpc");
    const auto source_index = compiler.get_consts()->find(std::string_view("/requester.lpc"));
    ASSERT_NE(source_index, ConstPool::INVALID_INDEX);
    EXPECT_EQ(program->source_file().data(), program->const_pool()->fetch_string(source_index)->view().data());
    const auto requester = LpcObject::create(fabric, "requester#1", program).lock();
    ASSERT_TRUE(requester);
    const auto method = fabric->make_shared_string("main");
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ((*requester)->call_method(&*method, &stack, &control, 0), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 14);
}

TEST_F(NativeCallTest, CallsLpcModulesWithStateKeywordsAndUsing) {
    LpcCompiler compiler;
    compiler.use_fabric(fabric);
    ASSERT_TRUE(compiler.parse("int total; int add(int n, ...options) { if (n == 3) total = 0; total += n; return total; }"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    LpcObject::create(fabric, "lpc", program);
    EXPECT_EQ(std::get<int64_t>(run(R"(
        int main() {
            mount ("lpc" => Module);
            Module::add(3, label = 2);
            using (Module) return ::add(4);
        }
    )")), 7);
    LpcCompiler caller;
    caller.use_fabric(fabric);
    ASSERT_TRUE(caller.parse("mount (\"lpc\" => M); int main() { return M::add(5); }"));
    auto calling = caller.generate_code();
    ASSERT_NE(calling, nullptr);
    lpcvm::Execution code(fabric);
    ASSERT_TRUE(calling->lookup_method("main", &code));
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ(code.execute(control, stack), 1);
    EXPECT_EQ(std::get<int64_t>(stack.top()), 12);
}

TEST_F(NativeCallTest, CachedLpcModuleCallsFollowRegistrationReplacement) {
    auto compile = [&](const char* source) {
        LpcCompiler compiler;
        compiler.use_fabric(fabric);
        EXPECT_TRUE(compiler.parse(source));
        return compiler.generate_code();
    };
    auto first = compile("int value() { return 1; }");
    auto second = compile("int value() { return 2; }");
    ASSERT_TRUE(first && second);
    auto old = LpcObject::create(fabric, "cached-module", first);
    auto caller = compile(R"(
        mount ("cached-module" => Module);
        int main() { return Module::value(); }
    )");
    ASSERT_TRUE(caller);
    lpcvm::Execution entry(fabric);
    ASSERT_TRUE(caller->lookup_method("main", &entry));
    for (int i = 0; i < 2; ++i) {
        lpcvm::DataStack stack;
        lpcvm::ReturnStack control;
        ASSERT_EQ(entry.execute(control, stack), 1);
        EXPECT_EQ(std::get<uint32_t>(stack.top()), 1u);
    }
    LpcObject::create(fabric, "cached-module", second);
    EXPECT_TRUE(old.expired());
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ(entry.execute(control, stack), 1);
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 2u);
}

TEST(FabricApplyTest, ObjectLoadingIsGuardedAndExistingObjectsBypassPolicy) {
    class LoadingRuntime : public ManagedRuntime {
    public:
        int loads = 0;
        lpcvm::ObjectHandle load_object(const lpcvm::PathType& path) override {
            ++loads;
            LpcCompiler compiler;
            compiler.use_fabric(shared_from_this());
            if (!compiler.parse("int value() { return 42; }")) return {};
            return LpcObject::create(shared_from_this(), path.generic_string(), compiler.generate_code());
        }
    };
    auto fabric = std::make_shared<LoadingRuntime>();
    lpcvm::ObjectRef result;
    for (const auto policy : {"int other() { return 1; }",
            "int object_load(string name, string source, object requester) { return 0; }",
            "int object_load(string name, string source, object requester) { return 1; }"}) {
        LpcCompiler compiler;
        compiler.use_fabric(fabric);
        ASSERT_TRUE(compiler.parse(policy));
        fabric->set_master(LpcObject::create(fabric, "master", compiler.generate_code()).lock());
        const bool allow = std::string_view(policy).find("return 1") != std::string_view::npos &&
            std::string_view(policy).find("object_load") != std::string_view::npos;
        EXPECT_EQ(lpcvm::apply_object_load(*fabric, result, "loaded", "caller", {}),
            allow ? LPCVM_APPLY_SUCCESS : LPCVM_APPLY_DENIED);
        EXPECT_EQ(fabric->loads, allow ? 1 : 0);
    }
    ASSERT_TRUE(result);
    EXPECT_EQ(lpcvm::apply_object_load(*fabric, result, "loaded", "caller", {}), LPCVM_APPLY_SUCCESS);
    EXPECT_EQ(fabric->loads, 1);
    fabric->set_master({});
    EXPECT_EQ(lpcvm::apply_object_load(*fabric, result, "another", "caller", {}), LPCVM_APPLY_SUCCESS);
    EXPECT_EQ(fabric->loads, 2);
}

TEST_F(NativeCallTest, ObjectUsingRetainsContextAcrossCallsAndReleasesOnEveryExit) {
    LpcCompiler target_compiler;
    target_compiler.use_fabric(fabric);
    ASSERT_TRUE(target_compiler.parse("int value(int n, ...rest) { return n; }"));
    auto target_program = target_compiler.generate_code();
    ASSERT_NE(target_program, nullptr);
    for (const auto* ending : {"", "return result;", "break;", "continue;", "result = 1 / 0;"}) {
        SCOPED_TRACE(ending);
        auto handle = LpcObject::create(fabric, "target", target_program);
        LpcCompiler compiler;
        const auto source = std::string(R"(
            int main(object target) {
                mount ("test" => Module);
                int result;
                int i;
                i = 0;
                while (i < 1) {
                    i++;
                    using (target) {
                        result = Module::drop(target);
                        using (Module) { result += ::value(); }
                        result += ->value(12, label = 1);
                        target = 0;
                        result += ->value(3);
        )") + ending + R"(
                    }
                }
                return result;
            }
        )";
        ASSERT_TRUE(compiler.parse(source));
        auto program = compiler.generate_code();
        ASSERT_NE(program, nullptr);
        lpcvm::Execution code(fabric);
        ASSERT_TRUE(program->lookup_method("main", &code));
        lpcvm::DataStack stack;
        lpcvm::ReturnStack control;
        stack.push(handle);
        if (std::string_view(ending) == "result = 1 / 0;") {
            EXPECT_THROW(code.execute(control, stack, 1), std::runtime_error);
        } else {
            ASSERT_EQ(code.execute(control, stack, 1), 1);
            EXPECT_EQ(std::get<int64_t>(stack.top()), 23);
            EXPECT_TRUE(control.empty());
        }
        EXPECT_TRUE(handle.expired());
    }
}

TEST_F(NativeCallTest, ObjectUsingRejectsInvalidAndExpiredContexts) {
    for (const SValue value : {SValue(int32_t{0}), SValue(lpcvm::ObjectHandle{})}) {
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse("int main(mixed target) { using (target) return ->value(); }"));
        auto program = compiler.generate_code();
        ASSERT_NE(program, nullptr);
        lpcvm::Execution code(fabric);
        ASSERT_TRUE(program->lookup_method("main", &code));
        lpcvm::DataStack stack;
        lpcvm::ReturnStack control;
        stack.push(value);
        EXPECT_THROW(code.execute(control, stack, 1), std::runtime_error);
    }
}

TEST_F(NativeCallTest, ObjectUsingCallsRequireMatchingLexicalContext) {
    for (const char* source : {
        "int main() { return ->value(); }",
        "int main(object target) { using (target) return ::value(); }",
        "int main(object target) { using (target) return .value(); }",
        "int main() { mount (\"test\" => M); using (M) return ->value(); }"
    }) {
        LpcCompiler compiler;
        ASSERT_TRUE(compiler.parse(source));
        EXPECT_EQ(compiler.generate_code(), nullptr);
    }
}

TEST_F(NativeCallTest, CatchRestoresUsingContextAfterNativeError) {
    EXPECT_EQ(std::get<int32_t>(run(R"(
        int main() {
            mount ("test" => Outer, "other" => Inner);
            using (Outer) {
                catch { using (Inner) { ::missing(); } };
                return ::value();
            }
        }
    )")), 7);
}
