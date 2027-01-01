// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>

#include <gtest/gtest.h>
#include <atomic>
#include <memory>
#include <optional>
#include <thread>
#include <type_traits>
#include "fabric_apply.hpp"
#include "lpc_types.hpp"
#include "lpc_compiler.hpp"
#include "object_class.hpp"
#include "object_state.hpp"
#include "symbol_table.hpp"
#include "vm_executor.hpp"
#include "vm_exception.hpp"
#include "vm_sandbox.hpp"

static_assert(!std::is_copy_constructible_v<ManagedRuntime>);

std::optional<bool> read_status(lpcvm::Object& object, ManagedRuntime& fabric, std::string_view name) {
    const auto identity = fabric.make_shared_string(name);
    return object.query_status(&*identity);
}

TEST(ObjectContainmentTest, MovesAndEjectsPreserveInventoryLinks) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto root = lpcvm::create_shared<lpcvm::Object>(runtime);
    auto other = lpcvm::create_shared<lpcvm::Object>(runtime);
    auto a = lpcvm::create_shared<lpcvm::Object>(runtime);
    auto b = lpcvm::create_shared<lpcvm::Object>(runtime);
    auto c = lpcvm::create_shared<lpcvm::Object>(runtime);
    lpcvm::ObjectHandle hr(root), ho(other), ha(a), hb(b), hc(c);

    ASSERT_TRUE(move_object(ha, hr));
    ASSERT_TRUE(move_object(hb, hr));
    ASSERT_TRUE(move_object(hc, hr));
    ASSERT_TRUE(move_object(ha, hr));
    EXPECT_EQ(root->get_first_inventory(), hc);
    EXPECT_EQ(c->get_next_inventory(), hb);
    EXPECT_EQ(b->get_next_inventory(), ha);

    ASSERT_TRUE(move_object(hb, ho));
    EXPECT_EQ(c->get_next_inventory(), ha);
    EXPECT_EQ(b->get_environment(), ho);
    EXPECT_EQ(other->get_first_inventory(), hb);
    EXPECT_FALSE(b->get_next_inventory());

    eject_object(hc);
    EXPECT_EQ(root->get_first_inventory(), ha);
    EXPECT_FALSE(c->get_environment());
    EXPECT_FALSE(c->get_next_inventory());
    eject_object(ha);
    EXPECT_FALSE(root->get_first_inventory());
    eject_object(ha);
    lpcvm::eject_object({});
}

TEST(ObjectContainmentTest, RejectsInvalidMovesWithoutChangingTheForest) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto foreign_runtime = std::make_shared<ManagedRuntime>();
    auto root = lpcvm::create_shared<lpcvm::Object>(runtime);
    auto child = lpcvm::create_shared<lpcvm::Object>(runtime);
    auto grandchild = lpcvm::create_shared<lpcvm::Object>(runtime);
    auto foreign = lpcvm::create_shared<lpcvm::Object>(foreign_runtime);
    lpcvm::ObjectHandle hr(root), hc(child), hg(grandchild), hf(foreign);
    ASSERT_TRUE(move_object(hc, hr));
    ASSERT_TRUE(move_object(hg, hc));
    EXPECT_FALSE(move_object(hr, hr));
    EXPECT_FALSE(move_object(hr, hg));
    EXPECT_FALSE(move_object(hc, hf));
    EXPECT_FALSE(move_object({}, hr));
    EXPECT_FALSE(move_object(hr, {}));
    EXPECT_EQ(root->get_first_inventory(), hc);
    EXPECT_EQ(child->get_environment(), hr);
    EXPECT_EQ(child->get_first_inventory(), hg);
    EXPECT_EQ(grandchild->get_environment(), hc);
    EXPECT_FALSE(foreign->get_first_inventory());

    runtime.reset();
    EXPECT_FALSE(move_object(hg, hr));
    EXPECT_EQ(child->get_first_inventory(), hg);
}

TEST(ObjectContainmentTest, ObjectLifetimeDetachesWeakLinks) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto parent = lpcvm::create_shared<lpcvm::Object>(runtime);
    auto first = lpcvm::create_shared<lpcvm::Object>(runtime);
    auto middle = lpcvm::create_shared<lpcvm::Object>(runtime);
    auto last = lpcvm::create_shared<lpcvm::Object>(runtime);
    auto nested = lpcvm::create_shared<lpcvm::Object>(runtime);
    lpcvm::ObjectHandle hp(parent), hf(first), hm(middle), hl(last), hn(nested);
    ASSERT_TRUE(move_object(hl, hp));
    ASSERT_TRUE(move_object(hm, hp));
    ASSERT_TRUE(move_object(hf, hp));
    ASSERT_TRUE(move_object(hn, hm));

    middle.reset();
    EXPECT_TRUE(hm.expired());
    EXPECT_EQ(first->get_next_inventory(), hl);
    EXPECT_FALSE(nested->get_environment());
    parent.reset();
    EXPECT_TRUE(hp.expired());
    EXPECT_FALSE(first->get_environment());
    EXPECT_FALSE(first->get_next_inventory());
    EXPECT_FALSE(last->get_environment());
}

TEST(ObjectContainmentTest, DetachesBeforeDerivedDestructorReleasesChildren) {
    struct Owner : lpcvm::Object {
        using Object::Object;
        lpcvm::ObjectRef retained;
    };
    auto runtime = std::make_shared<ManagedRuntime>();
    auto parent = lpcvm::create_shared<Owner>(runtime);
    auto first = lpcvm::create_shared<lpcvm::Object>(runtime);
    auto second = lpcvm::create_shared<lpcvm::Object>(runtime);
    lpcvm::ObjectHandle hp(parent), hf(first), hs(second);
    ASSERT_TRUE(move_object(hs, hp));
    ASSERT_TRUE(move_object(hf, hp));
    parent->retained = first;
    first.reset();
    parent.reset();
    EXPECT_TRUE(hf.expired());
    EXPECT_FALSE(second->get_environment());
    EXPECT_FALSE(second->get_next_inventory());
}

TEST(ObjectContainmentTest, RemovalAndReplacementDetachOnlyMatchingObjects) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto parent = LpcObject::create(runtime, "parent", nullptr);
    auto object = LpcObject::create(runtime, "object", nullptr);
    auto child = LpcObject::create(runtime, "child", nullptr);
    auto grandchild = LpcObject::create(runtime, "grandchild", nullptr);
    auto parent_ref = *parent.lock();
    auto object_ref = *object.lock();
    auto child_ref = *child.lock();
    auto grandchild_ref = *grandchild.lock();
    ASSERT_TRUE(move_object(object, parent));
    ASSERT_TRUE(move_object(child, object));
    ASSERT_TRUE(move_object(grandchild, child));

    runtime->emplace_object(object_ref);
    EXPECT_EQ(object_ref->get_environment(), parent);
    auto replacement = LpcObject::create(runtime, "object", nullptr);
    EXPECT_FALSE(parent_ref->get_first_inventory());
    EXPECT_FALSE(object_ref->get_environment());
    EXPECT_FALSE(object_ref->get_first_inventory());
    EXPECT_FALSE(child_ref->get_environment());
    EXPECT_EQ(child_ref->get_first_inventory(), grandchild);
    EXPECT_EQ(grandchild_ref->get_environment(), child);

    ASSERT_TRUE(move_object(object, parent));
    runtime->destruct_object(object);
    EXPECT_EQ(object_ref->get_environment(), parent);
    EXPECT_EQ(runtime->find_object("object"), replacement);
    ASSERT_TRUE(move_object(child, replacement));
    auto replacement_ref = *replacement.lock();
    runtime->destruct_object(replacement);
    EXPECT_FALSE(replacement_ref->get_first_inventory());
    EXPECT_FALSE(child_ref->get_environment());
    EXPECT_EQ(child_ref->get_first_inventory(), grandchild);
}

TEST(ObjectContainmentTest, FabricDestructionDetachesRegisteredObjects) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto registered = LpcObject::create(runtime, "registered", nullptr);
    auto retained = *registered.lock();
    auto root = lpcvm::create_shared<lpcvm::Object>(runtime);
    auto child = lpcvm::create_shared<lpcvm::Object>(runtime);
    auto unregistered_child = lpcvm::create_shared<lpcvm::Object>(runtime);
    lpcvm::ObjectHandle hr(root), hc(child), hu(unregistered_child);
    ASSERT_TRUE(move_object(registered, hr));
    ASSERT_TRUE(move_object(hc, registered));
    ASSERT_TRUE(move_object(hu, hc));
    runtime.reset();
    EXPECT_FALSE(root->get_first_inventory());
    EXPECT_FALSE(retained->get_environment());
    EXPECT_FALSE(retained->get_first_inventory());
    EXPECT_FALSE(child->get_environment());
    EXPECT_EQ(child->get_first_inventory(), hu);
    EXPECT_EQ(unregistered_child->get_environment(), hc);
    EXPECT_FALSE(move_object(hu, hr));
}

TEST(LpcSharedPtrTest, DynamicCastRetainsSuccessfulCastsOnly) {
    struct Derived : lpcvm::Object {
        using Object::Object;
    };
    struct Other : lpcvm::Object {
        using Object::Object;
    };
    lpcvm::ObjectRef object = lpcvm::create_shared<Derived>(nullptr);
    lpcvm::ObjectHandle handle(object);
    EXPECT_FALSE(object.dynamic_pointer_cast<Other>());
    EXPECT_EQ(handle.use_count(), 1u);
    auto derived = object.dynamic_pointer_cast<Derived>();
    ASSERT_TRUE(derived);
    EXPECT_EQ(handle.use_count(), 2u);
    object.reset();
    EXPECT_FALSE(handle.expired());
    EXPECT_FALSE(object.dynamic_pointer_cast<Derived>());
    derived.reset();
    EXPECT_TRUE(handle.expired());
}

TEST(LpcObjectTest, VirtualTableUsesPoolOwnedNameIdentities) {
    ManagedRuntime runtime;
    std::unique_ptr<VirtualTable> table;
    {
        ConstTable names(runtime);
        const auto visible = names.find_or_add(std::string_view("visible"));
        const auto hidden = names.find_or_add(std::string_view("hidden"));
        table = std::make_unique<VirtualTable>(names.freeze(), 2);
        VirtualTable::Binding binding{};
        binding.signature.b.is_function = 1;
        binding.signature.b.is_public = 1;
        binding.bytecode_offset = 7;
        ASSERT_TRUE(table->bind(0, binding));
        table->emplace(visible, 0);
        binding.signature.b.is_public = 0;
        ASSERT_TRUE(table->bind(1, binding));
        table->emplace(hidden, 1);
    }
    runtime.sweep_shared_strings();
    auto visible = runtime.make_shared_string("visible");
    auto hidden = runtime.make_shared_string("hidden");
    VirtualTable::Binding binding{};
    ASSERT_TRUE(table->lookup(static_cast<void*>(&*visible), binding));
    EXPECT_EQ(binding.bytecode_offset, 7);
    EXPECT_FALSE(table->lookup(static_cast<void*>(&*hidden), binding));
    EXPECT_TRUE(table->lookup(static_cast<void*>(&*hidden), binding, true));
    EXPECT_FALSE(table->lookup(nullptr, binding));
    EXPECT_TRUE(table->lookup("visible", binding));
    char name[] = "visible";
    EXPECT_TRUE(table->lookup(name, binding));
}

TEST(LpcObjectTest, QueryMemberReportsOnlyPublicMethods) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler parent_compiler;
    parent_compiler.use_fabric(runtime);
    ASSERT_TRUE(parent_compiler.parse(
        "int inherited() { return 1; } private int hidden_parent() { return 2; }"));
    auto parent = parent_compiler.generate_code();
    ASSERT_NE(parent, nullptr);

    LpcCompiler child_compiler;
    child_compiler.use_fabric(runtime);
    ASSERT_TRUE(child_compiler.parse(
        "int value; public int visible() { return 3; } "
        "private int hidden() { return 4; }"));
    auto child = child_compiler.generate_code();
    ASSERT_NE(child, nullptr);
    child->inherit_from(parent);

    lpcvm::ObjectRef object = lpcvm::create_shared<LpcObject>(runtime, child);
    auto query = [&](const char* name) {
        auto id = runtime->make_shared_string(name);
        return object->query_member(&*id);
    };
    EXPECT_EQ(query("visible"), lpcvm::Object::Method);
    EXPECT_EQ(query("inherited"), lpcvm::Object::Method);
    EXPECT_EQ(query("hidden"), lpcvm::Object::NotSupported);
    EXPECT_EQ(query("hidden_parent"), lpcvm::Object::NotSupported);
    EXPECT_EQ(query("value"), lpcvm::Object::NotSupported);
    EXPECT_EQ(query("missing"), lpcvm::Object::NotSupported);
    EXPECT_EQ(object->query_member(nullptr), lpcvm::Object::NotSupported);
    char visible_name[] = "visible";
    EXPECT_TRUE(child->lookup_method(visible_name, nullptr));
    EXPECT_TRUE(child->lookup_method("visible", nullptr));
    EXPECT_FALSE(child->lookup_method(nullptr, nullptr));

    SymbolSignature private_inheritance{};
    auto private_child = std::make_shared<ObjectClass>();
    private_child->inherit_from(parent, private_inheritance);
    lpcvm::ObjectRef private_object = lpcvm::create_shared<LpcObject>(runtime, private_child);
    auto inherited = runtime->make_shared_string("inherited");
    EXPECT_EQ(private_object->query_member(&*inherited), lpcvm::Object::NotSupported);

    lpcvm::ObjectRef empty = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    EXPECT_EQ(empty->query_member(&*inherited), lpcvm::Object::NotSupported);
}

TEST(LpcObjectTest, ObjectRequiresCompilationFabric) {
    auto compilation_fabric = std::make_shared<ManagedRuntime>();
    auto receiver_fabric = std::make_shared<ManagedRuntime>();
    std::shared_ptr<ObjectClass> program;
    {
        LpcCompiler compiler;
        compiler.use_fabric(compilation_fabric);
        ASSERT_TRUE(compiler.parse("int value() { return 0; } private int hidden() { return 0; }"));
        program = compiler.generate_code();
        ASSERT_NE(program, nullptr);
    }

    EXPECT_EQ(program->fabric(), compilation_fabric.get());
    ASSERT_NE(program->const_pool(), nullptr);
    EXPECT_EQ(program->const_pool()->fabric(), compilation_fabric.get());
    EXPECT_THROW(lpcvm::create_shared<LpcObject>(receiver_fabric, program), std::invalid_argument);
    lpcvm::Execution entry(receiver_fabric);
    EXPECT_THROW(receiver_fabric->lookup_lpc_status(*program, "missing"), std::invalid_argument);
    EXPECT_THROW(receiver_fabric->lookup_lpc_method(program, "value", entry), std::invalid_argument);
    auto object = lpcvm::create_shared<LpcObject>(compilation_fabric, program);
    EXPECT_THROW(program->require_fabric(receiver_fabric.get()), std::invalid_argument);
    auto foreign_name = receiver_fabric->make_shared_string("value");
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    EXPECT_EQ(object->query_member(&*foreign_name), lpcvm::Object::Method);
    ASSERT_EQ(object->call_method(&*foreign_name, &stack, &control, 0), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 0);
}

TEST(LpcObjectTest, CompiledObjectDoesNotRetainCompilationFabric) {
    std::weak_ptr<ManagedRuntime> lifetime;
    {
        auto runtime = std::make_shared<ManagedRuntime>();
        lifetime = runtime;
        {
            LpcCompiler compiler;
            compiler.use_fabric(runtime);
            ASSERT_TRUE(compiler.parse("int value() { return 0; }"));
            auto program = compiler.generate_code();
            ASSERT_NE(program, nullptr);
            LpcObject::create(runtime, "compiled-object", program);
        }
        EXPECT_EQ(runtime.use_count(), 1);
    }
    EXPECT_TRUE(lifetime.expired());
}

TEST(LpcObjectTest, StatusNameLookupUsesCompilationFabric) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse("int value; public status ready; private status secret;"));
    auto first = compiler.generate_code();
    ASSERT_NE(first, nullptr);
    LpcCompiler other;
    other.use_fabric(runtime);
    ASSERT_TRUE(other.parse("int value; public status ready;"));
    auto second = other.generate_code();
    ASSERT_NE(second, nullptr);

    runtime->sweep_shared_strings();
    const std::string query = "ready suffix";
    EXPECT_EQ(first->lookup_status(std::string_view(query).substr(0, 5)), 1u);
    EXPECT_FALSE(first->lookup_status(query));
    EXPECT_FALSE(first->lookup_status("secret"));
    EXPECT_EQ(second->lookup_status("ready"), 1u);
}

TEST(LpcObjectTest, StatusMetadataRequiresAndUsesConstantTable) {
    ManagedRuntime runtime;
    ConstTable constants(runtime);
    SymbolTable globals;
    SymbolSignature signature{};
    signature.b.data_type = T_STATUS;
    signature.b.is_public = 1;
    auto entry = std::make_shared<SymbolTable::Entry>("ready", signature);
    entry->value = uint32_t{1};
    globals.emplace("ready", entry);

    EXPECT_THROW(ObjectClass(2, nullptr, &globals), std::invalid_argument);
    ObjectClass program(2, &constants, &globals);
    EXPECT_EQ(program.lookup_status("ready"), 1u);
    EXPECT_EQ(program.const_pool()->string_count(), 1u);
    EXPECT_THROW(program.get_method(0), std::runtime_error);
}

TEST(LpcObjectTest, InheritanceRequiresOneCompilationFabric) {
    auto parent_fabric = std::make_shared<ManagedRuntime>();
    auto child_fabric = std::make_shared<ManagedRuntime>();
    std::shared_ptr<ObjectClass> parent;
    std::shared_ptr<ObjectClass> child;
    {
        LpcCompiler parent_compiler;
        parent_compiler.use_fabric(parent_fabric);
        ASSERT_TRUE(parent_compiler.parse("public status ready; int value() { return 0; }"));
        parent = parent_compiler.generate_code();
        ASSERT_NE(parent, nullptr);
        LpcCompiler child_compiler;
        child_compiler.use_fabric(child_fabric);
        ASSERT_TRUE(child_compiler.parse("int other() { return 0; }"));
        child = child_compiler.generate_code();
        ASSERT_NE(child, nullptr);
    }
    EXPECT_THROW(child->inherit_from(parent), std::invalid_argument);

    auto mutable_parent = std::make_shared<ObjectClass>();
    EXPECT_EQ(mutable_parent->fabric(), nullptr);
    child->inherit_from(mutable_parent);
    auto unbound_child = std::make_shared<ObjectClass>();
    unbound_child->inherit_from(child);
    EXPECT_EQ(unbound_child->fabric(), nullptr);
    EXPECT_NO_THROW(unbound_child->require_fabric(child_fabric.get()));
    EXPECT_THROW(unbound_child->require_fabric(parent_fabric.get()), std::invalid_argument);
    EXPECT_THROW(unbound_child->inherit_from(parent), std::invalid_argument);
    lpcvm::Execution entry(child_fabric);
    EXPECT_FALSE(child_fabric->lookup_lpc_status(*child, "ready"));
    EXPECT_FALSE(child_fabric->lookup_lpc_method(child, "value", entry));
    *mutable_parent = *parent;
    EXPECT_EQ(child->fabric(), child_fabric.get());
    EXPECT_EQ(unbound_child->fabric(), nullptr);
    EXPECT_THROW(child->freeze(), std::invalid_argument);
    EXPECT_THROW(child_fabric->lookup_lpc_status(*child, "ready"), std::invalid_argument);
    EXPECT_THROW(child_fabric->lookup_lpc_method(child, "value", entry), std::invalid_argument);
    EXPECT_THROW(lpcvm::create_shared<LpcObject>(child_fabric, child), std::invalid_argument);
}

TEST(LpcObjectTest, StatusAndMethodBindingsKeepIndependentInheritedLookups) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler parent_compiler;
    parent_compiler.use_fabric(runtime);
    ASSERT_TRUE(parent_compiler.parse("public status status_name = 1; int method_name() { return 4; }"));
    auto parent = parent_compiler.generate_code();
    ASSERT_NE(parent, nullptr);

    LpcCompiler child_compiler;
    child_compiler.use_fabric(runtime);
    ASSERT_TRUE(child_compiler.parse(
        "public status method_name = 1; int status_name() { return 7; } "
        "int invoke() { return status_name(); }"));
    auto child = child_compiler.generate_code();
    ASSERT_NE(child, nullptr);
    child->inherit_from(parent);

    EXPECT_TRUE(child->is_status_variable(0));
    EXPECT_FALSE(child->is_status_variable(1));
    EXPECT_EQ(child->lookup_status("method_name"), 0u);
    EXPECT_EQ(child->lookup_status("status_name"), 1u);
    EXPECT_TRUE(child->lookup_method("method_name", nullptr));
    EXPECT_TRUE(child->lookup_method("status_name", nullptr));
    auto object = lpcvm::create_shared<LpcObject>(runtime, child);
    EXPECT_EQ(child->state_layout().num_statuses, 2u);
    auto invoke = runtime->make_shared_string("invoke");
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ(object->call_method(&*invoke, &stack, &control, 0), 1);
    ASSERT_TRUE(std::holds_alternative<uint32_t>(stack.top()));
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 7u);
    EXPECT_EQ(read_status(*object, *runtime, "status_name"), true);

    LpcCompiler private_compiler;
    private_compiler.use_fabric(runtime);
    ASSERT_TRUE(private_compiler.parse("private status status_name;"));
    auto private_child = private_compiler.generate_code();
    ASSERT_NE(private_child, nullptr);
    private_child->inherit_from(parent);
    EXPECT_FALSE(private_child->lookup_status("status_name"));
    private_child->freeze();
    EXPECT_EQ(private_child->state_layout().num_statuses, 2u);
}

TEST(LpcObjectTest, StatusesArePrivateUnlessExplicitlyPublic) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(R"(
        status implicit = 1;
        private status hidden = 1;
        public status exposed = 1;
        int read_private() { return implicit; }
        int read_hidden() { return hidden; }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto object = lpcvm::create_shared<LpcObject>(runtime, program);
    EXPECT_EQ(read_status(*object, *runtime, "implicit"), std::nullopt);
    EXPECT_EQ(read_status(*object, *runtime, "hidden"), std::nullopt);
    EXPECT_EQ(read_status(*object, *runtime, "exposed"), true);
    auto method = runtime->make_shared_string("read_private");
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ(object->call_method(&*method, &stack, &control, 0), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 1);
    stack.pop();
    method = runtime->make_shared_string("read_hidden");
    ASSERT_EQ(object->call_method(&*method, &stack, &control, 0), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 1);
}

TEST(LpcObjectTest, StatusIdentityRespectsVisibilityAndOwnsState) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse("public status visible; status hidden = 1;"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto first = lpcvm::create_shared<LpcObject>(runtime, program);
    auto second = lpcvm::create_shared<LpcObject>(runtime, program);
    auto visible = runtime->make_shared_string("visible");
    auto hidden = runtime->make_shared_string("hidden");
    auto missing = runtime->make_shared_string("missing");
    EXPECT_EQ(first->query_status(&*visible), false);
    EXPECT_TRUE(first->set_status(&*visible, true));
    EXPECT_EQ(first->query_status(&*visible), true);
    EXPECT_EQ(second->query_status(&*visible), false);
    EXPECT_EQ(first->query_status(&*hidden), std::nullopt);
    EXPECT_FALSE(first->set_status(&*hidden, false));
    EXPECT_FALSE(first->set_status(&*missing, true));
    EXPECT_EQ(first->query_status(nullptr), std::nullopt);
    EXPECT_FALSE(first->set_status(nullptr, true));
}

TEST(ObjectStatusTest, NativeIdentitiesUseSharedPackedStorage) {
    class NativeStatuses : public lpcvm::Object {
    public:
        explicit NativeStatuses(const std::shared_ptr<ManagedRuntime>& runtime) : Object(runtime) {
            for (int i = 0; i < 130; ++i)
                names.push_back(runtime->make_shared_string("status" + std::to_string(i)));
            initialize_status_storage(names.size());
        }
        void reset_storage(std::size_t count) { initialize_status_storage(count); }
        std::vector<LpcStringRef> names;
    protected:
        std::optional<std::size_t> resolve_status(void* identity) const override {
            for (std::size_t i = 0; i < names.size(); ++i)
                if (identity_matches(identity, names[i]))
                    return i;
            return std::nullopt;
        }
    };
    auto runtime = std::make_shared<ManagedRuntime>();
    auto first = lpcvm::create_shared<NativeStatuses>(runtime);
    auto second = lpcvm::create_shared<NativeStatuses>(runtime);
    for (auto index : {0, 7, 8, 63, 64, 119, 120, 129}) {
        SCOPED_TRACE(index);
        auto* identity = &*first->names[index];
        EXPECT_EQ(first->query_status(identity), false);
        ASSERT_TRUE(first->set_status(identity, true));
        EXPECT_EQ(first->query_status(identity), true);
        EXPECT_EQ(second->query_status(identity), false);
        ASSERT_TRUE(first->set_status(identity, false));
        EXPECT_EQ(first->query_status(identity), false);
    }
    for (auto index : {7, 8, 119, 120})
        ASSERT_TRUE(first->set_status(&*first->names[index], true));
    ASSERT_TRUE(first->set_status(&*first->names[8], false));
    EXPECT_EQ(first->query_status(&*first->names[7]), true);
    EXPECT_EQ(first->query_status(&*first->names[8]), false);
    EXPECT_EQ(first->query_status(&*first->names[119]), true);
    EXPECT_EQ(first->query_status(&*first->names[120]), true);
    auto missing = runtime->make_shared_string("missing");
    EXPECT_FALSE(first->set_status(&*missing, true));
    EXPECT_EQ(first->query_status(&*missing), std::nullopt);
    first->reset_storage(0);
    EXPECT_THROW(first->query_status(&*first->names[0]), std::out_of_range);
    first->reset_storage(130);
    EXPECT_EQ(first->query_status(&*first->names[7]), false);
    EXPECT_EQ(first->query_status(&*first->names[120]), false);
    ASSERT_TRUE(first->set_status(&*first->names[0], true));
    first->reset_storage(1);
    EXPECT_EQ(first->query_status(&*first->names[0]), false);
    EXPECT_THROW(first->set_status(&*first->names[1], true), std::out_of_range);
    first->reset_storage(121);
    ASSERT_TRUE(first->set_status(&*first->names[120], true));
    EXPECT_EQ(first->query_status(&*first->names[120]), true);
}

TEST(LpcObjectTest, StatusBytecodeRequiresItsOwningObject) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse("status flag = 1; int read() { return flag; } int write() { return flag = 0; }"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto object = lpcvm::create_shared<LpcObject>(runtime, program);
    for (const auto* name : {"read", "write"}) {
        SCOPED_TRACE(name);
        lpcvm::Execution entry(runtime);
        ASSERT_TRUE(program->lookup_method(name, &entry));
        lpcvm::DataStack stack;
        lpcvm::ReturnStack control;
        EXPECT_THROW(entry.execute(control, stack), std::runtime_error);
        EXPECT_EQ(entry.with_object(object).execute(control, stack), 1);
    }
}

TEST(LpcObjectTest, InstancesFreezeTheEntireClassGraphAndKeepTheirLayout) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse("public status ready = 1; int value = 7; int read() { return value + ready; }"));
    auto parent = compiler.generate_code();
    ASSERT_NE(parent, nullptr);
    auto child = std::make_shared<ObjectClass>(1);
    child->inherit_from(parent);
    EXPECT_THROW(child->state_layout(), std::runtime_error);
    auto instance = lpcvm::create_shared<LpcObject>(runtime, child);
    const auto* layout = &child->state_layout();

    auto extra = std::make_shared<ObjectClass>(1);
    EXPECT_THROW(child->inherit_from(extra), std::runtime_error);
    EXPECT_THROW(parent->inherit_from(extra), std::runtime_error);
    EXPECT_THROW(*parent = ObjectClass(), std::runtime_error);
    auto unrelated = std::make_shared<ObjectClass>();
    unrelated->inherit_from(extra);
    EXPECT_EQ(&child->state_layout(), layout);

    auto copy = std::make_shared<ObjectClass>(*child);
    EXPECT_THROW(copy->state_layout(), std::runtime_error);
    EXPECT_NO_THROW(copy->inherit_from(extra));
    auto second = lpcvm::create_shared<LpcObject>(runtime, copy);
    EXPECT_NE(&copy->state_layout(), layout);
    EXPECT_EQ(copy->state_layout().slots.size(), 4u);
    EXPECT_EQ(child->state_layout().slots.size(), 3u);

    ObjectClass assigned;
    assigned = *child;
    EXPECT_THROW(assigned.state_layout(), std::runtime_error);
    assigned.inherit_from(extra);
    assigned.freeze();
    EXPECT_EQ(assigned.state_layout().slots.size(), 4u);
    EXPECT_NE(&assigned.state_layout(), layout);

    lpcvm::Execution entry(runtime);
    ASSERT_TRUE(child->lookup_method("read", &entry));
    EXPECT_EQ(entry.var0_, 1u);
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    ASSERT_EQ(entry.with_object(instance).execute(control, stack), 1);
    EXPECT_EQ(std::get<int64_t>(stack.top()), 8);
}

TEST(LpcObjectTest, FailedLayoutBuildDoesNotFreezeClassGraph) {
    auto parent = std::make_shared<ObjectClass>(1);
    auto child = std::make_shared<ObjectClass>();
    child->inherit_from(parent);
    child->inherit_from(std::make_shared<ObjectClass>(1));
    parent->inherit_from(std::make_shared<ObjectClass>(1));

    EXPECT_THROW(child->freeze(), std::runtime_error);
    EXPECT_THROW(child->state_layout(), std::runtime_error);
    EXPECT_THROW(parent->state_layout(), std::runtime_error);
    EXPECT_NO_THROW(parent->inherit_from(std::make_shared<ObjectClass>()));
}

TEST(LpcObjectTest, ReplacingUnfrozenAncestorInvalidatesLookupCaches) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto parent = std::make_shared<ObjectClass>();
    auto child = std::make_shared<ObjectClass>();
    child->inherit_from(parent);
    lpcvm::Execution entry(runtime);
    EXPECT_FALSE(runtime->lookup_lpc_status(*child, "ready"));
    EXPECT_FALSE(runtime->lookup_lpc_method(child, "value", entry));

    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse("public status ready; int value() { return 7; }"));
    auto replacement = compiler.generate_code();
    ASSERT_NE(replacement, nullptr);
    *parent = *replacement;
    EXPECT_EQ(runtime->lookup_lpc_status(*child, "ready"), 0u);
    ASSERT_TRUE(runtime->lookup_lpc_method(child, "value", entry));

    auto object = lpcvm::create_shared<LpcObject>(runtime, child);
    EXPECT_EQ(child->state_layout().num_statuses, 1u);
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    ASSERT_EQ(entry.with_object(object).execute(control, stack), 1);
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 7u);
}

TEST(LpcObjectTest, ConcurrentInstancesShareTheFrozenLayout) {
    auto program = std::make_shared<ObjectClass>(1);
    std::atomic<bool> start{false};
    std::atomic<bool> failed{false};
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([&] {
            while (!start.load(std::memory_order_acquire))
                std::this_thread::yield();
            for (int j = 0; j < 100; ++j) {
                auto object = lpcvm::create_shared<LpcObject>(nullptr, program);
                object->variable_at(0).value = int32_t{j};
                if (std::get<int32_t>(object->variable_at(0).value) != j)
                    failed.store(true);
            }
        });
    }
    start.store(true, std::memory_order_release);
    for (auto& thread : threads)
        thread.join();
    EXPECT_FALSE(failed.load());
}

TEST(LpcObjectTest, StatusInitializersAndAssignmentsArePerInstanceBooleans) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(R"(
        public status active = initial();
        public status from_self = self->active;
        public status unset;
        private status secret = 1;
        int evaluations;
        int initial() { return 42; }
        int set(mixed value) { return active = value; }
        int get() { return active; }
        int set_temporary() { return active = "a" + "b"; }
        object identity(object other) { evaluations += 1; return other; }
        int once(object other) { evaluations = 0; identity(other)->active; return evaluations; }
        int inspect(object other) {
            return other->active + other->from_self * 2 + other->unset * 4;
        }
        int inspect_secret(object other) { return other->secret; }
        int inspect_missing(object other) { return other->absent; }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr) << compiler.messages().back().text;
    auto first = lpcvm::create_shared<LpcObject>(runtime, program);
    auto second = lpcvm::create_shared<LpcObject>(runtime, program);
    EXPECT_EQ(read_status(*first, *runtime, "active"), true);
    EXPECT_EQ(read_status(*first, *runtime, "from_self"), true);
    EXPECT_EQ(read_status(*first, *runtime, "unset"), false);
    EXPECT_EQ(read_status(*first, *runtime, "secret"), std::nullopt);
    EXPECT_EQ(read_status(*first, *runtime, "get"), std::nullopt);
    auto method = runtime->make_shared_string("set");
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    stack.push(int32_t{0});
    ASSERT_EQ(first->call_method(&*method, &stack, &control, 1), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 0);
    EXPECT_EQ(read_status(*first, *runtime, "active"), false);
    EXPECT_EQ(read_status(*second, *runtime, "active"), true);
    stack.pop();
    stack.push(runtime->make_shared_string(""));
    ASSERT_EQ(first->call_method(&*method, &stack, &control, 1), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 1);
    EXPECT_EQ(read_status(*first, *runtime, "active"), true);
    stack.pop();
    stack.push(lpcvm::ObjectHandle(second));
    auto inspect = runtime->make_shared_string("inspect");
    ASSERT_EQ(first->call_method(&*inspect, &stack, &control, 1), 1);
    EXPECT_EQ(std::get<int64_t>(stack.top()), 3);
    stack.pop();
    auto inspect_secret = runtime->make_shared_string("inspect_secret");
    lpcvm::DataStack secret_stack;
    lpcvm::ReturnStack secret_control;
    secret_stack.push(lpcvm::ObjectHandle(second));
    EXPECT_THROW(first->call_method(&*inspect_secret, &secret_stack, &secret_control, 1),
                 std::runtime_error);
    auto inspect_missing = runtime->make_shared_string("inspect_missing");
    lpcvm::DataStack missing_stack;
    lpcvm::ReturnStack missing_control;
    missing_stack.push(lpcvm::ObjectHandle(second));
    EXPECT_THROW(first->call_method(&*inspect_missing, &missing_stack, &missing_control, 1),
                 std::runtime_error);
    stack.push(lpcvm::ObjectHandle(second));
    auto once = runtime->make_shared_string("once");
    ASSERT_EQ(first->call_method(&*once, &stack, &control, 1), 1);
    EXPECT_EQ(std::get<int64_t>(stack.top()), 1);
    stack.pop();
    stack.push(lpcvm::ObjectHandle{});
    ASSERT_EQ(first->call_method(&*method, &stack, &control, 1), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 0);
    stack.pop();
    auto temporary = runtime->make_shared_string("set_temporary");
    ASSERT_EQ(first->call_method(&*temporary, &stack, &control, 0), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 1);
    lpcvm::DataStack invalid_stack;
    lpcvm::ReturnStack invalid_control;
    invalid_stack.push(lpcvm::ObjectHandle{});
    EXPECT_THROW(first->call_method(&*inspect, &invalid_stack, &invalid_control, 1), std::runtime_error);
}

TEST(LpcObjectTest, StatusStoragePacksBitsAcrossWordBoundaries) {
    auto runtime = std::make_shared<ManagedRuntime>();
    std::string source;
    for (int i = 0; i < 130; ++i) {
        source += "public status s" + std::to_string(i) + (i == 0 ? " = 1;\n" : ";\n");
        if (i == 31 || i == 95)
            source += "int value" + std::to_string(i) + ";\n";
    }
    source += R"(
        int change() {
            s0 = 0; s63 = 1; s64 = 1; s129 = 1;
            value31 = 17; value95 = 23;
            return value31 + value95;
        }
    )";
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(source));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    program->freeze();
    const auto& layout = program->state_layout();
    EXPECT_EQ(layout.num_values, 2u);
    EXPECT_EQ(layout.num_statuses, 130u);
    auto first = lpcvm::create_shared<LpcObject>(runtime, program);
    auto second = lpcvm::create_shared<LpcObject>(runtime, program);
    EXPECT_THROW(first->variable_at(0), std::runtime_error);
    EXPECT_EQ(read_status(*first, *runtime, "s0"), true);
    EXPECT_EQ(read_status(*first, *runtime, "s63"), false);
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    auto change = runtime->make_shared_string("change");
    ASSERT_EQ(first->call_method(&*change, &stack, &control, 0), 1);
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 40u);
    EXPECT_EQ(read_status(*first, *runtime, "s0"), false);
    EXPECT_EQ(read_status(*first, *runtime, "s63"), true);
    EXPECT_EQ(read_status(*first, *runtime, "s64"), true);
    EXPECT_EQ(read_status(*first, *runtime, "s129"), true);
    EXPECT_EQ(read_status(*second, *runtime, "s0"), true);
    EXPECT_EQ(read_status(*second, *runtime, "s63"), false);
    EXPECT_EQ(read_status(*second, *runtime, "s64"), false);
    EXPECT_EQ(read_status(*second, *runtime, "s129"), false);
}

TEST(LpcObjectTest, StatusQueryCacheHandlesDifferentClassesAndNativeObjects) {
    class NativeStatus : public lpcvm::Object {
    public:
        explicit NativeStatus(std::shared_ptr<ManagedRuntime> runtime)
            : Object(runtime), ready_name(runtime->make_shared_string("ready")) {
            initialize_status_storage(1);
            set_status_at(0, true);
        }
        LpcStringRef ready_name;
    protected:
        std::optional<std::size_t> resolve_status(void* identity) const override {
            return identity == &*ready_name ? std::optional<std::size_t>(0) : std::nullopt;
        }
    };

    auto runtime = std::make_shared<ManagedRuntime>();
    auto foreign = std::make_shared<ManagedRuntime>();
    auto compile = [](const std::shared_ptr<ManagedRuntime>& owner, std::string_view source) {
        LpcCompiler compiler;
        compiler.use_fabric(owner);
        EXPECT_TRUE(compiler.parse(std::string(source)));
        return compiler.generate_code();
    };
    auto reader_program = compile(runtime, R"(
        int ready(object target) { return target->ready; }
        int other(object target) { return target->other; }
    )");
    auto first_program = compile(runtime, "public status ready = 1; public status other; int set(int n) { return ready = n; }");
    auto second_program = compile(foreign, "int value; public status other = 1; public status ready;");
    auto hidden_program = compile(runtime, "private status ready = 1;");
    ASSERT_TRUE(reader_program && first_program && second_program && hidden_program);
    auto reader = lpcvm::create_shared<LpcObject>(runtime, reader_program);
    auto first = lpcvm::create_shared<LpcObject>(runtime, first_program);
    auto second = lpcvm::create_shared<LpcObject>(foreign, second_program);
    auto hidden = lpcvm::create_shared<LpcObject>(runtime, hidden_program);
    auto native = lpcvm::create_shared<NativeStatus>(foreign);
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    auto query = [&](const lpcvm::ObjectRef& target, const char* method) {
        stack.push(lpcvm::ObjectHandle(target));
        auto name = runtime->make_shared_string(method);
        EXPECT_EQ(reader->call_method(&*name, &stack, &control, 1), 1);
        const auto result = std::get<int32_t>(stack.top());
        stack.pop();
        return result;
    };
    EXPECT_EQ(query(first, "ready"), 1);
    EXPECT_EQ(query(first, "ready"), 1);
    auto set = runtime->make_shared_string("set");
    stack.push(int32_t{0});
    ASSERT_EQ(first->call_method(&*set, &stack, &control, 1), 1);
    stack.pop();
    EXPECT_EQ(query(first, "ready"), 0);
    stack.push(int32_t{1});
    ASSERT_EQ(first->call_method(&*set, &stack, &control, 1), 1);
    stack.pop();
    EXPECT_EQ(query(first, "ready"), 1);
    EXPECT_EQ(query(second, "ready"), 0);
    EXPECT_EQ(query(second, "other"), 1);
    EXPECT_EQ(query(first, "other"), 0);
    EXPECT_THROW(query(hidden, "ready"), std::runtime_error);
    EXPECT_THROW(query(hidden, "ready"), std::runtime_error);
    EXPECT_EQ(query(native, "ready"), 1);
    ASSERT_TRUE(native->set_status(&*native->ready_name, false));
    EXPECT_EQ(query(native, "ready"), 0);
    EXPECT_EQ(query(first, "ready"), 1);
    std::weak_ptr<ObjectClass> first_lifetime = first_program;
    first.reset();
    first_program.reset();
    EXPECT_TRUE(first_lifetime.expired());
    EXPECT_EQ(query(second, "ready"), 0);
}

TEST(LpcObjectTest, FabricStatusProviderPrecedesCachedAndNativeFallbacks) {
    class StatusFabric : public ManagedRuntime {
    public:
        std::optional<bool> query_object_status(const lpcvm::ObjectRef& object, const LpcString& name) override {
            if (&*object != target || (name.view() != "ready" && name.view() != "dynamic"))
                return std::nullopt;
            const auto interned = find_shared_string(name.view());
            EXPECT_TRUE(interned.has_value());
            if (interned)
                EXPECT_EQ(&**interned, &name);
            ++calls;
            if (fail)
                throw std::runtime_error("status provider failure");
            return provided;
        }
        lpcvm::Object* target = nullptr;
        std::optional<bool> provided;
        int calls = 0;
        bool fail = false;
    };
    class NativeStatus : public lpcvm::Object {
    public:
        explicit NativeStatus(const std::shared_ptr<ManagedRuntime>& fabric)
            : Object(fabric), ready(fabric->make_shared_string("ready")) {}
        std::optional<bool> query_status(void* identity) const override {
            if (identity != &*ready)
                return std::nullopt;
            return true;
        }
        LpcStringRef ready;
    };
    auto runtime = std::make_shared<StatusFabric>();
    auto caller_fabric = std::make_shared<ManagedRuntime>();
    auto compile = [](const std::shared_ptr<ManagedRuntime>& owner, std::string_view source) {
        LpcCompiler compiler;
        compiler.use_fabric(owner);
        EXPECT_TRUE(compiler.parse(std::string(source)));
        return compiler.generate_code();
    };
    auto reader_program = compile(caller_fabric, R"(
        int ready(object target) { return target->ready; }
        int dynamic(object target) { return target->dynamic; }
    )");
    auto target_program = compile(runtime, "public status ready = 1; int local() { return ready; }");
    ASSERT_TRUE(reader_program && target_program);
    auto reader = lpcvm::create_shared<LpcObject>(caller_fabric, reader_program);
    auto target = lpcvm::create_shared<LpcObject>(runtime, target_program);
    auto native = lpcvm::create_shared<NativeStatus>(runtime);
    runtime->target = &*target;
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    auto query = [&](const lpcvm::ObjectRef& object, const char* method) {
        lpcvm::DataStack query_stack;
        lpcvm::ReturnStack query_control;
        query_stack.push(lpcvm::ObjectHandle(object));
        auto name = caller_fabric->make_shared_string(method);
        EXPECT_EQ(reader->call_method(&*name, &query_stack, &query_control, 1), 1);
        const auto result = std::get<int32_t>(query_stack.top());
        return result;
    };

    EXPECT_EQ(query(target, "ready"), 1);
    EXPECT_THROW(query(target, "dynamic"), std::runtime_error);
    runtime->provided = false;
    EXPECT_EQ(query(target, "ready"), 0);
    runtime->provided = true;
    EXPECT_EQ(query(target, "dynamic"), 1);
    runtime->provided.reset();
    EXPECT_EQ(query(target, "ready"), 1);
    EXPECT_THROW(query(target, "dynamic"), std::runtime_error);
    EXPECT_EQ(runtime->calls, 6);

    auto ready = caller_fabric->make_shared_string("ready");
    bool value = false;
    runtime->provided = false;
    EXPECT_EQ(lpcvm::apply_object_status(value, target, &*ready), LPCVM_APPLY_SUCCESS);
    EXPECT_FALSE(value);
    EXPECT_EQ(read_status(*target, *runtime, "ready"), true);
    auto local = runtime->make_shared_string("local");
    ASSERT_EQ(target->call_method(&*local, &stack, &control, 0), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 1);
    stack.pop();

    runtime->target = &*native;
    EXPECT_EQ(query(native, "ready"), 0);
    runtime->provided.reset();
    EXPECT_EQ(query(native, "ready"), 1);
    EXPECT_EQ(lpcvm::apply_object_status(value, native, &*ready), LPCVM_APPLY_SUCCESS);
    EXPECT_TRUE(value);
    runtime->fail = true;
    EXPECT_THROW(lpcvm::apply_object_status(value, native, &*ready), std::runtime_error);
    stack.push(lpcvm::ObjectHandle(native));
    EXPECT_THROW(reader->call_method(&*ready, &stack, &control, 1), std::runtime_error);
}

TEST(LpcObjectTest, StatusQueryCacheInvalidatesWhenAnAncestorChanges) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler reader_compiler;
    reader_compiler.use_fabric(runtime);
    ASSERT_TRUE(reader_compiler.parse("int read(object target) { return target->ready; }"));
    auto reader_program = reader_compiler.generate_code();
    LpcCompiler parent_compiler;
    parent_compiler.use_fabric(runtime);
    ASSERT_TRUE(parent_compiler.parse("public status ready = 1;"));
    auto added_parent = parent_compiler.generate_code();
    ASSERT_TRUE(reader_program && added_parent);
    auto ancestor = std::make_shared<ObjectClass>();
    auto child = std::make_shared<ObjectClass>();
    child->inherit_from(ancestor);
    auto reader = lpcvm::create_shared<LpcObject>(runtime, reader_program);
    EXPECT_FALSE(runtime->lookup_lpc_status(*child, "ready"));
    ancestor->inherit_from(added_parent);
    EXPECT_EQ(runtime->lookup_lpc_status(*child, "ready"), 0u);
    auto read = runtime->make_shared_string("read");
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    auto new_target = lpcvm::create_shared<LpcObject>(runtime, child);
    EXPECT_THROW(ancestor->inherit_from(std::make_shared<ObjectClass>()), std::runtime_error);
    EXPECT_THROW(*child = ObjectClass(), std::runtime_error);
    stack.push(lpcvm::ObjectHandle(new_target));
    ASSERT_EQ(reader->call_method(&*read, &stack, &control, 1), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 1);
    stack.pop();

    LpcCompiler override_compiler;
    override_compiler.use_fabric(runtime);
    ASSERT_TRUE(override_compiler.parse("public status ready;"));
    auto overriding_parent = override_compiler.generate_code();
    ASSERT_NE(overriding_parent, nullptr);
    auto copied_child = std::make_shared<ObjectClass>(*child);
    copied_child->inherit_from(overriding_parent);
    auto copied_target = lpcvm::create_shared<LpcObject>(runtime, copied_child);
    stack.push(lpcvm::ObjectHandle(new_target));
    ASSERT_EQ(reader->call_method(&*read, &stack, &control, 1), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 1);
    stack.pop();
    stack.push(lpcvm::ObjectHandle(copied_target));
    ASSERT_EQ(reader->call_method(&*read, &stack, &control, 1), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 0);
}

TEST(LpcObjectTest, StatusQueryCachePublishesConsistentConcurrentEntries) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler first_compiler;
    first_compiler.use_fabric(runtime);
    ASSERT_TRUE(first_compiler.parse("public status ready;"));
    auto first_program = first_compiler.generate_code();
    LpcCompiler second_compiler;
    second_compiler.use_fabric(runtime);
    ASSERT_TRUE(second_compiler.parse("int value; public status ready;"));
    auto second_program = second_compiler.generate_code();
    ASSERT_TRUE(first_program && second_program);
    std::atomic<bool> inconsistent{false};
    auto worker = [&](const ObjectClass& program, std::size_t expected) {
        for (int i = 0; i < 20000; ++i) {
            if (runtime->lookup_lpc_status(program, "ready") != expected ||
                runtime->lookup_lpc_status(program, "missing"))
                inconsistent.store(true);
        }
    };
    std::thread first(worker, std::cref(*first_program), 0);
    std::thread second(worker, std::cref(*second_program), 1);
    first.join();
    second.join();
    EXPECT_FALSE(inconsistent.load());
}

TEST(LpcObjectTest, StatusQueryCacheUsesEachObjectsLayout) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto compile = [&](const char* source) {
        LpcCompiler compiler;
        compiler.use_fabric(runtime);
        EXPECT_TRUE(compiler.parse(source));
        return compiler.generate_code();
    };
    auto parent = compile("public status other; public status ready = 1;");
    auto replacement = compile("int other; public status ready;");
    ASSERT_TRUE(parent && replacement);
    auto child = std::make_shared<ObjectClass>();
    child->inherit_from(parent);
    auto old_object = lpcvm::create_shared<LpcObject>(runtime, child);
    auto ready = runtime->make_shared_string("ready");
    EXPECT_EQ(lpcvm::detail::query_object_status(old_object, &*ready), true);

    EXPECT_THROW(*parent = *replacement, std::runtime_error);
    auto new_child = std::make_shared<ObjectClass>();
    new_child->inherit_from(replacement);
    auto new_object = lpcvm::create_shared<LpcObject>(runtime, new_child);
    EXPECT_EQ(lpcvm::detail::query_object_status(new_object, &*ready), false);
    EXPECT_EQ(lpcvm::detail::query_object_status(old_object, &*ready), true);
    EXPECT_EQ(lpcvm::detail::query_object_status(new_object, &*ready), false);
}

TEST(LpcObjectTest, StatusQueryNamesSupportExtendedBytecodeOperands) {
    auto runtime = std::make_shared<ManagedRuntime>();
    std::string source;
    for (int i = 0; i < 260; ++i)
        source += "public status s" + std::to_string(i) + (i == 259 ? " = 1;\n" : ";\n");
    for (int i = 0; i < 260; ++i)
        source += "int q" + std::to_string(i) + "(object target) { return target->s" +
                  std::to_string(i) + "; }\n";
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(source));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    ASSERT_GT(compiler.get_consts()->find(std::string_view("s259")) &
                  ConstPool::STRING_REF_INDEX_MASK, 255u);
    auto object = lpcvm::create_shared<LpcObject>(runtime, program);
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    for (int pass = 0; pass < 2; ++pass) {
        for (int n = 0; n < 260; ++n) {
            const int i = pass ? 259 - n : n;
            auto method = runtime->make_shared_string("q" + std::to_string(i));
            stack.push(lpcvm::ObjectHandle(object));
            ASSERT_EQ(object->call_method(&*method, &stack, &control, 1), 1);
            EXPECT_EQ(std::get<int32_t>(stack.pop()), i == 259 ? 1 : 0);
        }
    }
}

TEST(LpcObjectTest, FailedStatusInitializerDoesNotReplaceRegisteredObject) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto original = LpcObject::create(runtime, "target", nullptr);
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse("status fail = 1 / 0;"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    EXPECT_THROW(LpcObject::create(runtime, "target", program), std::runtime_error);
    EXPECT_EQ(runtime->find_object("target"), original);
}

TEST(LpcObjectTest, DeclarationInitializersRunOnceBeforeCreateAndForClones) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(R"(
        int first = 2;
        public status ready = first;
        int second = first + ready;
        const int fixed = 11;
        int create(int increment) { first += increment; return first; }
        int read() { return first * 100 + second * 10 + fixed; }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    EXPECT_FALSE(program->lookup_method(VirtualTable::initializer_name, nullptr));
    auto blueprint = LpcObject::create(runtime, "declarations", program);
    auto clone = runtime->clone_object(blueprint);
    auto first = blueprint.lock();
    auto second = clone.lock();
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    auto read = runtime->make_shared_string("read");
    auto create = runtime->make_shared_string("create");
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ((*first)->call_method(&*read, &stack, &control, 0), 1);
    EXPECT_EQ(std::get<int64_t>(stack.pop()), 241);
    EXPECT_EQ(read_status(**first, *runtime, "ready"), true);
    for (int i = 0; i < 2; ++i) {
        stack.push(int32_t{5});
        ASSERT_EQ((*first)->call_method(&*create, &stack, &control, 1), 1);
        stack.pop();
    }
    ASSERT_EQ((*first)->call_method(&*read, &stack, &control, 0), 1);
    EXPECT_EQ(std::get<int64_t>(stack.pop()), 1241);
    ASSERT_EQ((*second)->call_method(&*read, &stack, &control, 0), 1);
    EXPECT_EQ(std::get<int64_t>(stack.pop()), 241);
}

TEST(LpcObjectTest, FailedVariableInitializerDoesNotReplaceRegisteredObject) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto original = LpcObject::create(runtime, "target", nullptr);
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse("int fail = 1 / 0;"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    EXPECT_THROW(LpcObject::create(runtime, "target", program), std::runtime_error);
    EXPECT_EQ(runtime->find_object("target"), original);
}

TEST(LpcObjectTest, InheritedStatusesUseEachInstancesInheritedState) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler parent_compiler;
    parent_compiler.use_fabric(runtime);
    ASSERT_TRUE(parent_compiler.parse(R"(
        public status inherited = 7;
        private status hidden = 1;
        int clear() { return inherited = 0; }
    )"));
    auto parent = parent_compiler.generate_code();
    ASSERT_NE(parent, nullptr);
    LpcObject::create(runtime, "parent", parent);
    LpcCompiler child_compiler;
    child_compiler.use_fabric(runtime);
    ASSERT_TRUE(child_compiler.parse(R"(
        inherit "parent";
        public status child = self->inherited;
    )"));
    auto child = child_compiler.generate_code();
    ASSERT_NE(child, nullptr);
    auto first = lpcvm::create_shared<LpcObject>(runtime, child);
    auto second = lpcvm::create_shared<LpcObject>(runtime, child);
    EXPECT_EQ(read_status(*first, *runtime, "inherited"), true);
    EXPECT_EQ(read_status(*first, *runtime, "child"), true);
    EXPECT_EQ(read_status(*first, *runtime, "hidden"), std::nullopt);
    auto clear = runtime->make_shared_string("clear");
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ(first->call_method(&*clear, &stack, &control, 0), 1);
    EXPECT_EQ(read_status(*first, *runtime, "inherited"), false);
    EXPECT_EQ(read_status(*second, *runtime, "inherited"), true);
    EXPECT_EQ(read_status(*first, *runtime, "child"), true);
    LpcCompiler private_compiler;
    private_compiler.use_fabric(runtime);
    ASSERT_TRUE(private_compiler.parse("private inherit \"parent\";"));
    auto private_program = private_compiler.generate_code();
    ASSERT_NE(private_program, nullptr);
    auto private_object = lpcvm::create_shared<LpcObject>(runtime, private_program);
    EXPECT_EQ(read_status(*private_object, *runtime, "inherited"), std::nullopt);
    LpcCompiler shadow_compiler;
    shadow_compiler.use_fabric(runtime);
    ASSERT_TRUE(shadow_compiler.parse("inherit \"parent\"; private status inherited;"));
    EXPECT_EQ(shadow_compiler.generate_code(), nullptr);
    LpcCompiler implicit_shadow_compiler;
    implicit_shadow_compiler.use_fabric(runtime);
    ASSERT_TRUE(implicit_shadow_compiler.parse("inherit \"parent\"; status inherited;"));
    EXPECT_EQ(implicit_shadow_compiler.generate_code(), nullptr);
}

TEST(LpcObjectTest, StatusInitializersRunForNamedClones) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse("public status enabled = 1; int disable() { return enabled = 0; }"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    const auto blueprint = LpcObject::create(runtime, "blueprint", program);
    const auto clone = runtime->clone_object(blueprint);
    const auto blueprint_ref = blueprint.lock();
    const auto clone_ref = clone.lock();
    ASSERT_TRUE(blueprint_ref);
    ASSERT_TRUE(clone_ref);
    EXPECT_EQ(read_status(**clone_ref, *runtime, "enabled"), true);
    auto disable = runtime->make_shared_string("disable");
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    ASSERT_EQ((*blueprint_ref)->call_method(&*disable, &stack, &control, 0), 1);
    EXPECT_EQ(read_status(**blueprint_ref, *runtime, "enabled"), false);
    EXPECT_EQ(read_status(**clone_ref, *runtime, "enabled"), true);
}

TEST(LpcObjectTest, RepeatedInheritedStatusesUseTheSelectedStatePath) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler parent_compiler;
    parent_compiler.use_fabric(runtime);
    ASSERT_TRUE(parent_compiler.parse("public status enabled = 1; int clear() { return enabled = 0; }"));
    auto parent = parent_compiler.generate_code();
    ASSERT_NE(parent, nullptr);
    LpcObject::create(runtime, "parent", parent);
    LpcCompiler child_compiler;
    child_compiler.use_fabric(runtime);
    ASSERT_TRUE(child_compiler.parse(R"(
        inherit "parent" => Left;
        inherit "parent" => Right;
        int clear_left() { return Left.clear(); }
        int clear_right() { return Right.clear(); }
    )"));
    auto program = child_compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto object = lpcvm::create_shared<LpcObject>(runtime, program);
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    auto clear_left = runtime->make_shared_string("clear_left");
    auto clear_right = runtime->make_shared_string("clear_right");
    EXPECT_EQ(read_status(*object, *runtime, "enabled"), true);
    ASSERT_EQ(object->call_method(&*clear_left, &stack, &control, 0), 1);
    EXPECT_EQ(read_status(*object, *runtime, "enabled"), true);
    stack.pop();
    ASSERT_EQ(object->call_method(&*clear_right, &stack, &control, 0), 1);
    EXPECT_EQ(read_status(*object, *runtime, "enabled"), false);
}

TEST(LpcObjectTest, CallMethodExecutesWithArgumentsStateAndFabric) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse(
        "int value; int main() { return 42; } "
        "void set(int n) { value = n; } int get() { return value; } "
        "string join(string s) { return s + \"!\"; }"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto object = *LpcObject::create(runtime, "test/call", program).lock();
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    auto call = [&](const char* name, int argc) {
        auto id = runtime->make_shared_string(name);
        return object->call_method(&*id, &stack, &control, argc);
    };
    EXPECT_EQ(call("main", 0), 1);
    ASSERT_TRUE(std::holds_alternative<uint32_t>(stack.top()));
    EXPECT_EQ(std::get<uint32_t>(stack.pop()), 42u);
    stack.push(int32_t{99}); // caller's stack prefix
    control.push(nullptr, 0, 0, 0, nullptr, nullptr, {});
    stack.push(int32_t{17});
    EXPECT_EQ(call("set", 1), 0);
    ASSERT_EQ(stack.size(), 1u);
    EXPECT_EQ(call("get", 0), 1);
    ASSERT_TRUE(std::holds_alternative<int32_t>(stack.top()));
    EXPECT_EQ(std::get<int32_t>(stack.pop()), 17);
    stack.push_temp_string("hello");
    EXPECT_EQ(call("join", 1), 1);
    EXPECT_EQ(stack.top_string(), "hello!");
    stack.pop();
    EXPECT_EQ(std::get<int32_t>(stack.top()), 99);
    EXPECT_EQ(control.size(), 1u);
}

TEST(LpcObjectTest, CallMethodRejectsInvalidRequestsWithoutChangingStacks) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto object = lpcvm::create_shared<LpcObject>(runtime, std::make_shared<ObjectClass>());
    auto id = runtime->make_shared_string("missing");
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    stack.push_temp_string("argument");
    control.push(nullptr, 7, 3, 0, nullptr, nullptr, {});
    EXPECT_EQ(object->call_method(&*id, &stack, &control, 1), -1);
    EXPECT_EQ(object->call_method(nullptr, &stack, &control, 1), -1);
    EXPECT_EQ(object->call_method(&*id, nullptr, &control, 1), -1);
    EXPECT_EQ(object->call_method(&*id, &stack, nullptr, 1), -1);
    EXPECT_EQ(object->call_method(&*id, &stack, &control, -1), -1);
    EXPECT_EQ(object->call_method(&*id, &stack, &control, 2), -1);
    auto empty = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    EXPECT_EQ(empty->call_method(&*id, &stack, &control, 1), -1);
    ASSERT_EQ(stack.size(), 1u);
    EXPECT_EQ(stack.top_string(), "argument");
    ASSERT_EQ(control.size(), 1u);
    EXPECT_EQ(control.top().fp, 7u);
    EXPECT_EQ(control.top().vbp, 3u);
}

TEST(LpcObjectTest, CallMethodDistinguishesKeywordAndPositionalMappings) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse("mapping collect(...rest) { return rest; }"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto object = lpcvm::create_shared<LpcObject>(runtime, program);
    auto method = runtime->make_shared_string("collect");
    auto mapping = runtime->make_container<LpcMappingRef>();
    const auto key = runtime->make_shared_string("label");
    (*mapping)[{key}].value = int32_t{42};
    for (bool keyword : {false, true}) {
        lpcvm::DataStack stack;
        lpcvm::ReturnStack control;
        stack.push(mapping);
        ASSERT_EQ(object->call_method(&*method, &stack, &control, 1, keyword), 1);
        auto result = std::get<LpcMappingRef>(stack.top());
        const auto* entry = result->find({keyword ? SValue(key) : SValue(int32_t{0})});
        ASSERT_NE(entry, nullptr);
        if (keyword)
            EXPECT_EQ(std::get<int32_t>(entry->value), 42);
        else
            EXPECT_EQ(std::get<LpcMappingRef>(entry->value), mapping);
    }
}

TEST(LpcObjectTest, CallMethodPropagatesExceptionWithObjectContext) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    ASSERT_TRUE(compiler.parse("int fail() { return 1 / 0; }"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto object = lpcvm::create_shared<LpcObject>(runtime, program);
    auto id = runtime->make_shared_string("fail");
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    try {
        object->call_method(&*id, &stack, &control, 0);
        FAIL() << "Expected division by zero";
    } catch (const lpcvm::Exception<std::runtime_error>& error) {
        EXPECT_EQ(error.party(), lpcvm::ObjectRef(object));
        EXPECT_EQ(error.func_name(), "fail");
    }
}
static_assert(!std::is_copy_assignable_v<ManagedRuntime>);
static_assert(!std::is_move_constructible_v<ManagedRuntime>);
static_assert(!std::is_move_assignable_v<ManagedRuntime>);
static_assert(std::is_same_v<decltype(std::declval<ManagedRuntime&>().objects()),
                             const ManagedRuntime::ObjectTable&>);

TEST(ManagedRuntimeTest, ScopeExitReleasesObjectsAndStrings) {
    lpcvm::ObjectHandle object;
    lpcvm::Handle<LpcString, LpcStringRef> string;
    {
        auto runtime = std::make_shared<ManagedRuntime>();
        EXPECT_TRUE(runtime->objects().empty());

        auto owned = runtime->make_shared_string("test/string");
        string = decltype(string)(owned);
        owned = {};

        object = LpcObject::create(runtime, "test/object", nullptr);
        EXPECT_FALSE(object.expired());
        EXPECT_FALSE(string.expired());
    }
    EXPECT_TRUE(object.expired());
    EXPECT_TRUE(string.expired());
}

TEST(ManagedRuntimeTest, ExceptionUnwindingReleasesOwnedResources) {
    lpcvm::ObjectHandle object;
    lpcvm::Handle<LpcString, LpcStringRef> string;
    EXPECT_THROW({
        auto runtime = std::make_shared<ManagedRuntime>();

        auto owned = runtime->make_shared_string("test/string");
        string = decltype(string)(owned);
        owned = {};

        object = LpcObject::create(runtime, "test/object", nullptr);
        throw std::runtime_error("test failure");
    }, std::runtime_error);
    EXPECT_TRUE(object.expired());
    EXPECT_TRUE(string.expired());
}

TEST(LpcObjectHandleTest, LockRetainsObjectUntilStrongReferenceIsReleased) {
    LpcObject::HandleType handle;
    std::optional<lpcvm::ObjectRef> locked;
    {
        auto owner = lpcvm::create_shared<LpcObject>(nullptr, std::make_shared<ObjectClass>());
        handle = LpcObject::HandleType(owner);
        locked = handle.lock();
        ASSERT_TRUE(locked.has_value());
        lpcvm::ObjectRef owner_ref = owner;
        EXPECT_EQ(*locked, owner_ref);
    }

    EXPECT_TRUE(handle.lock().has_value());
    locked.reset();
    EXPECT_TRUE(handle.expired());
    EXPECT_FALSE(handle.lock().has_value());
}

TEST(LpcObjectHandleTest, HandleOutlivesObject) {
    auto owner = std::make_optional<LpcObjectRef>(lpcvm::create_shared<LpcObject>(nullptr, std::make_shared<ObjectClass>()));
    auto h1 = LpcObject::HandleType(*owner);
    auto h2 = h1;
    owner.reset();
    EXPECT_FALSE(h1.lock().has_value());
    h1 = LpcObject::HandleType{};
    EXPECT_TRUE(h2.expired());
}

TEST(LpcObjectTest, CreatingDuplicateNameReplacesWithoutInvalidatingOldName) {
    auto sb = std::make_shared<lpcvm::Sandbox>("/mudlib");
    auto old_object = LpcObject::create(sb, "duplicate-name", std::make_shared<ObjectClass>());
    auto old_ref = old_object.lock();
    ASSERT_TRUE(old_ref.has_value());

    auto new_object = LpcObject::create(sb, "duplicate-name", std::make_shared<ObjectClass>());
    auto new_ref = new_object.lock();
    ASSERT_TRUE(new_ref.has_value());

    EXPECT_EQ((*old_ref)->name(), "duplicate-name");
    EXPECT_EQ((*old_ref)->name(), (*new_ref)->name());
    EXPECT_EQ(sb->find_object("duplicate-name"), new_object);

    sb->destruct_object(old_object);
    EXPECT_EQ(sb->find_object("duplicate-name"), new_object);
    sb->destruct_object(new_object);
    EXPECT_FALSE(sb->find_object("duplicate-name"));
}

TEST(LpcObjectTest, RegistrationRejectsInvalidObjectsWithoutChangingTable) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto other = std::make_shared<ManagedRuntime>();
    auto existing = LpcObject::create(runtime, "std/player", nullptr);
    auto foreign = LpcObject::create(other, "std/player", nullptr);
    auto unnamed = lpcvm::create_shared<LpcObject>(runtime, nullptr);

    EXPECT_THROW(runtime->emplace_object({}), std::invalid_argument);
    EXPECT_THROW(runtime->emplace_object(unnamed), std::invalid_argument);
    EXPECT_THROW(runtime->emplace_object(*foreign.lock()), std::invalid_argument);
    EXPECT_EQ(runtime->find_object("std/player"), existing);
    EXPECT_EQ(other->find_object("std/player"), foreign);
    EXPECT_EQ(runtime->objects().size(), 1u);
}

TEST(LpcObjectTest, RegistrationCanReinsertTheSameObject) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto handle = LpcObject::create(runtime, "std/player", nullptr);
    auto existing = runtime->find_object("std/player").lock();
    ASSERT_TRUE(existing.has_value());
    EXPECT_EQ(runtime->emplace_object(*existing), handle);
    auto retained = *handle.lock();
    runtime->destruct_object(handle);
    EXPECT_EQ(runtime->emplace_object(retained), handle);
    auto found = runtime->find_object("std/player").lock();
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(*found, retained);
}

TEST(LpcObjectTest, ReplacementKeyUsesNewObjectNameStorage) {
    class UninternedRuntime : public ManagedRuntime {
    public:
        LpcStringRef make_shared_string(std::string_view value) override {
            return allocate_shared_string(value);
        }
    };
    auto runtime = std::make_shared<UninternedRuntime>();
    auto old_handle = LpcObject::create(runtime, "std/player", nullptr);
    auto old_ref = runtime->find_object("std/player").lock();
    ASSERT_TRUE(old_ref.has_value());
    const auto old_name = (*old_ref)->name();
    auto new_handle = LpcObject::create(runtime, "std/player", nullptr);
    auto new_ref = runtime->find_object("std/player").lock();
    ASSERT_TRUE(new_ref.has_value());
    const auto new_name = (*new_ref)->name();
    EXPECT_NE(old_name.data(), new_name.data());
    old_ref.reset();
    EXPECT_TRUE(old_handle.expired());
    const auto& table = runtime->objects();
    ASSERT_EQ(table.size(), 1u);
    EXPECT_EQ(table.begin()->first.data(), new_name.data());
    EXPECT_EQ(runtime->find_object("std/player"), new_handle);
}

TEST(LpcObjectTest, NameSharesRuntimeStringAndSurvivesObjectDestruction) {
    auto runtime = std::make_shared<ManagedRuntime>();
    std::string input = "std/player";
    auto handle = LpcObject::create(runtime, input, nullptr);
    input.assign("changed");

    auto name_opt = runtime->find_shared_string("std/player");
    ASSERT_TRUE(name_opt.has_value());
    auto name_ref = *name_opt;
    const auto bytes = runtime->shared_string_allocation_size();
    EXPECT_GT(bytes, 0u);

    // The object's reference alone protects both its name and the table key.
    lpcvm::Handle<LpcString, LpcStringRef> weak(name_ref);
    name_ref = {};
	name_opt.reset();
    EXPECT_EQ(runtime->sweep_shared_strings(), 0u);
    EXPECT_FALSE(weak.expired());
    ASSERT_TRUE(runtime->find_object("std/player"));
    runtime->destruct_object(handle);
    EXPECT_TRUE(handle.expired());
    EXPECT_FALSE(runtime->find_object("std/player"));

    // The expired object handle must not retain the string.
    EXPECT_EQ(runtime->sweep_shared_strings(), bytes);
    EXPECT_TRUE(weak.expired());
    EXPECT_EQ(runtime->shared_string_allocation_size(), 0u);
}

TEST(LpcObjectTest, NameSurvivesRuntimeDestruction) {
    lpcvm::ObjectRef object;
    {
        auto runtime = std::make_shared<ManagedRuntime>();
        auto handle = LpcObject::create(runtime, "std/player", nullptr);
        object = *handle.lock();
        EXPECT_EQ(object->retain_fabric(), runtime);
    }
    EXPECT_FALSE(object->retain_fabric());
    EXPECT_EQ(object->name(), "std/player");
}

TEST(LpcObjectTest, UnnamedObjectHasNullNameAndCanBeDestructed) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto object = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    EXPECT_TRUE(object->name().empty());
    EXPECT_NO_THROW(runtime->destruct_object(LpcObject::HandleType(object)));
}

TEST(LpcObjectTest, EmptyNameIsRejectedBeforeInterning) {
    auto runtime = std::make_shared<ManagedRuntime>();
    EXPECT_THROW(LpcObject::create(runtime, "", nullptr), std::invalid_argument);
    EXPECT_EQ(runtime->shared_string_allocation_size(), 0u);
}

TEST(LpcObjectTest, NullFabricIsRejected) {
    EXPECT_THROW(LpcObject::create(nullptr, "std/player", nullptr), std::invalid_argument);
}

TEST(LpcObjectTest, RegistrationRejectsObjectWithExpiredFabric) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto handle = LpcObject::create(runtime, "std/player", nullptr);
    auto object = *handle.lock();
    runtime.reset();
    EXPECT_FALSE(object->retain_fabric());
    auto other = std::make_shared<ManagedRuntime>();
    EXPECT_THROW(other->emplace_object(object), std::invalid_argument);
    EXPECT_TRUE(other->objects().empty());
}

// Thread-confinement contract: counts are plain integers, not atomics.
static_assert(std::is_same_v<decltype(LpcObjectRef::ControlBlock::ref_count), uint32_t>);
static_assert(std::is_same_v<decltype(LpcObjectRef::ControlBlock::weak_count), uint32_t>);
static_assert(sizeof(LpcObjectRef::ControlBlock) == (sizeof(void*) == 8 ? 16 : 12));
static_assert(sizeof(LpcObjectRef) == sizeof(void*));
static_assert(sizeof(LpcObject::HandleType) == sizeof(void*));

TEST(LpcSharedPtrTest, CopyAndDestroyTrackStrongCount) {
    auto a = lpcvm::create_shared<LpcObject>(nullptr, std::make_shared<ObjectClass>());
    EXPECT_EQ(a.use_count(), 1u);
    {
        LpcObjectRef b = a;
        EXPECT_TRUE(a == b);
        EXPECT_EQ(a.use_count(), 2u);
        LpcObjectRef c = std::move(b);
        EXPECT_EQ(a.use_count(), 2u);
        EXPECT_EQ(b.use_count(), 0u);
    }
    auto other = lpcvm::create_shared<LpcObject>(nullptr, std::make_shared<ObjectClass>());
    EXPECT_FALSE(a == other);
    EXPECT_TRUE(a == a);

    LpcObjectRef empty_a;
    LpcObjectRef empty_b;
    EXPECT_TRUE(empty_a == empty_b);
    EXPECT_FALSE(a == empty_a);

    EXPECT_EQ(a.use_count(), 1u);
    a = a;
    EXPECT_EQ(a.use_count(), 1u);
}

TEST(LpcSharedPtrTest, ConstructFromLockResultRetainsObject) {
    auto owner = lpcvm::create_shared<int>(42);
    lpcvm::Handle<int, lpcvm::SharedPtr<int>> handle(owner);
    {
        lpcvm::SharedPtr<int> locked = handle.lock();
        EXPECT_EQ(owner.use_count(), 2u);
        owner = {};
        EXPECT_FALSE(handle.expired());
        EXPECT_EQ(locked.use_count(), 1u);
        EXPECT_EQ(*locked, 42);
    }
    EXPECT_TRUE(handle.expired());
    lpcvm::SharedPtr<int> expired = handle.lock();
    EXPECT_FALSE(expired);
    EXPECT_EQ(expired.use_count(), 0u);
}

TEST(LpcSharedPtrTest, ConstructFromOptionalCopiesOrMovesOwnership) {
    auto owner = lpcvm::create_shared<int>(42);
    std::optional<lpcvm::SharedPtr<int>> source(owner);
    {
        lpcvm::SharedPtr<int> copied(source);
        EXPECT_TRUE(*source == owner);
        EXPECT_TRUE(copied == owner);
        EXPECT_EQ(owner.use_count(), 3u);
        lpcvm::SharedPtr<int> moved(std::move(source));
        ASSERT_TRUE(source.has_value());
        EXPECT_FALSE(*source);
        EXPECT_TRUE(moved == owner);
        EXPECT_EQ(owner.use_count(), 3u);
    }
    EXPECT_EQ(owner.use_count(), 1u);

    lpcvm::SharedPtr<int> null_value(source);
    EXPECT_FALSE(null_value);
    EXPECT_EQ(null_value.use_count(), 0u);
    source.reset();
    lpcvm::SharedPtr<int> empty(source);
    EXPECT_FALSE(empty);
    EXPECT_EQ(empty.use_count(), 0u);
}

TEST(LpcHandleTest, CopyAndDestroyTrackWeakCount) {
    auto owner = lpcvm::create_shared<LpcObject>(nullptr, std::make_shared<ObjectClass>());
    auto h = LpcObject::HandleType(owner);
    EXPECT_EQ(h.weak_count(), 1u);
    {
        auto h2 = h;
        EXPECT_EQ(h.weak_count(), 2u);
        auto h3 = std::move(h2);
        EXPECT_EQ(h.weak_count(), 2u);
        h3 = h;
        EXPECT_EQ(h.weak_count(), 2u);
    }
    EXPECT_EQ(h.weak_count(), 1u);
    EXPECT_EQ(h.use_count(), 1u); // weak handles never extend lifetime
}

TEST(LpcHandleTest, LockIncrementsStrongCountAndDefaultHandleIsExpired) {
    LpcObject::HandleType empty;
    EXPECT_TRUE(empty.expired());
    EXPECT_FALSE(empty.lock().has_value());

    auto owner = lpcvm::create_shared<LpcObject>(nullptr, std::make_shared<ObjectClass>());
    auto h = LpcObject::HandleType(owner);
    {
        auto locked = h.lock();
        ASSERT_TRUE(locked.has_value());
        EXPECT_EQ(owner.use_count(), 2u);
    }
    EXPECT_EQ(owner.use_count(), 1u);
}

TEST(LpcHandleTest, HandleHeldAcrossLastStrongReleaseExpiresSafely) {
    auto owner = std::make_optional<LpcObjectRef>(lpcvm::create_shared<LpcObject>(nullptr, std::make_shared<ObjectClass>()));
    auto h = LpcObject::HandleType(*owner);
    owner.reset();
    EXPECT_TRUE(h.expired());
    EXPECT_EQ(h.use_count(), 0u);
    EXPECT_EQ(h.weak_count(), 1u); // only this handle keeps the block alive
}

namespace {
struct Probe {
    Probe(bool* destroyed, std::optional<lpcvm::Handle<Probe, lpcvm::SharedPtr<Probe>>>* self_handle)
        : destroyed_(destroyed), self_handle_(self_handle) {}
    ~Probe() {
        *destroyed_ = true;
        self_handle_->reset(); // handle destroyed re-entrantly during ~Probe must not free the block
    }
    bool* destroyed_;
    std::optional<lpcvm::Handle<Probe, lpcvm::SharedPtr<Probe>>>* self_handle_;
};
}

TEST(LpcSharedPtrTest, HandleReleasedInsideDestructorDoesNotDoubleFree) {
    bool destroyed = false;
    std::optional<lpcvm::Handle<Probe, lpcvm::SharedPtr<Probe>>> self;
    {
        auto p = lpcvm::create_shared<Probe>(&destroyed, &self);
        self.emplace(p);
    }
    EXPECT_TRUE(destroyed);
    EXPECT_FALSE(self.has_value());
}

TEST(LpcSharedPtrTest, DefaultConstructedIsNull) {
    LpcObjectRef p;
    EXPECT_FALSE(p);
    EXPECT_EQ(p.use_count(), 0u);
    LpcArrayRef a;
    EXPECT_FALSE(a);
    auto copy = p;
    EXPECT_FALSE(copy);
}
