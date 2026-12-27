// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>

#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <type_traits>
#include "lpc_types.hpp"
#include "lpc_compiler.hpp"
#include "object_class.hpp"
#include "vm_executor.hpp"
#include "vm_exception.hpp"
#include "vm_sandbox.hpp"

static_assert(!std::is_copy_constructible_v<ManagedRuntime>);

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

TEST(LpcObjectTest, QueryMemberReportsOnlyPublicMethods) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler parent_compiler;
    ASSERT_TRUE(parent_compiler.parse(
        "int inherited() { return 1; } private int hidden_parent() { return 2; }"));
    auto parent = parent_compiler.generate_code();
    ASSERT_NE(parent, nullptr);

    LpcCompiler child_compiler;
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

    SymbolSignature private_inheritance{};
    private_inheritance.b.is_private = true;
    auto private_child = std::make_shared<ObjectClass>();
    private_child->inherit_from(parent, private_inheritance);
    lpcvm::ObjectRef private_object = lpcvm::create_shared<LpcObject>(runtime, private_child);
    auto inherited = runtime->make_shared_string("inherited");
    EXPECT_EQ(private_object->query_member(&*inherited), lpcvm::Object::NotSupported);

    lpcvm::ObjectRef empty = lpcvm::create_shared<LpcObject>(runtime, nullptr);
    EXPECT_EQ(empty->query_member(&*inherited), lpcvm::Object::NotSupported);
}

TEST(LpcObjectTest, CallMethodExecutesWithArgumentsStateAndFabric) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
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
