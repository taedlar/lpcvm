// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "config.hpp"
#include "fabric_apply.hpp"
#include "vm_sandbox.hpp"
#include "vm_executor.hpp"
#include "lpc_compiler.hpp"
#include "native_module.hpp"
#include "object_class.hpp"
#include "object_state.hpp"
#include <gtest/gtest.h>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>

using namespace lpcvm;

namespace {
class SandboxFileTest : public ::testing::Test {
protected:
    std::filesystem::path temporary;
    std::filesystem::path root;
    struct CloseFile {
        void operator()(FILE* file) const { std::fclose(file); }
    };
    using File = std::unique_ptr<FILE, CloseFile>;

    void SetUp() override {
        std::random_device random;
        do {
            temporary = std::filesystem::temp_directory_path() /
                ("lpcvm-sandbox-" + std::to_string(random()));
        } while (!std::filesystem::create_directory(temporary));
        root = temporary / "mudlib";
        std::filesystem::create_directories(root / "std");
        std::filesystem::create_directory(temporary / "mudlib-other");
        std::ofstream(root / "std/player.lpc") << "int x;\n";
        std::ofstream(temporary / "mudlib-other/secret") << "secret";
    }

    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(temporary, error);
    }

    File open(Sandbox& sandbox, const char* path, const char* mode) {
        return File(sandbox.file_open(path, mode));
    }
};
}

TEST(SandboxMaintenanceTest, RunsEnabledTasksAtTheirDeadlines) {
    using Clock = ManagedRuntime::MaintenanceClock;
    using namespace std::chrono_literals;
    Sandbox sandbox(".");
    const Clock::time_point start{};
    auto garbage = sandbox.make_container<LpcArrayRef>(2);
    lpcvm::Handle<LpcArray, LpcArrayRef> weak(garbage);
    (*garbage)[0].value = garbage;
    (*garbage)[1].value = sandbox.make_shared_string("garbage payload");
    garbage.reset();
    { auto buffer = sandbox.make_buffer(); }

    sandbox.maintain(start + 100s);
    EXPECT_FALSE(weak.expired());
    sandbox.configure_maintenance({1s, 2s, 3s}, start);
    sandbox.maintain(start + 999ms);
    EXPECT_FALSE(weak.expired());
    sandbox.maintain(start + 1s);
    EXPECT_TRUE(weak.expired());
    EXPECT_TRUE(sandbox.find_shared_string("garbage payload"));
    sandbox.maintain(start + 2s);
    EXPECT_FALSE(sandbox.find_shared_string("garbage payload"));
    EXPECT_EQ(sandbox.buffer_pool_stats().small_buffers, 1u);
    sandbox.maintain(start + 3s);
    EXPECT_EQ(sandbox.buffer_pool_stats().small_buffers, 0u);
}

TEST(SandboxMaintenanceTest, ValidatesIntervalsAndRetriesFailedTasks) {
    using Clock = ManagedRuntime::MaintenanceClock;
    using namespace std::chrono_literals;
    struct FailingSandbox : Sandbox {
        using Sandbox::Sandbox;
        int sweeps = 0;
        std::size_t sweep_shared_strings() override {
            if (++sweeps == 1)
                throw std::runtime_error("sweep failed");
            return Sandbox::sweep_shared_strings();
        }
    } sandbox(".");
    const Clock::time_point start{};
    sandbox.configure_maintenance({std::nullopt, 1s, std::nullopt}, start);
    EXPECT_THROW(sandbox.configure_maintenance({1s, 0s, std::nullopt}, start),
                 std::invalid_argument);
    EXPECT_THROW(sandbox.maintain(start + 1s), std::runtime_error);
    sandbox.maintain(start + 1s);
    EXPECT_EQ(sandbox.sweeps, 2);
    sandbox.maintain(start + 1500ms);
    EXPECT_EQ(sandbox.sweeps, 2);
    sandbox.maintain(start + 10s);
    EXPECT_EQ(sandbox.sweeps, 3);
    sandbox.maintain(start + 10s);
    EXPECT_EQ(sandbox.sweeps, 3);
}

TEST(SandboxMaintenanceTest, SweepsStringsReleasedByCollectionInSamePass) {
    using Clock = ManagedRuntime::MaintenanceClock;
    using namespace std::chrono_literals;
    Sandbox sandbox(".");
    auto garbage = sandbox.make_container<LpcArrayRef>(2);
    (*garbage)[0].value = garbage;
    (*garbage)[1].value = sandbox.make_shared_string("released payload");
    garbage.reset();
    const Clock::time_point start{};
    sandbox.configure_maintenance({1s, 1s, std::nullopt}, start);
    sandbox.maintain(start + 1s);
    EXPECT_FALSE(sandbox.find_shared_string("released payload"));
}

TEST(SandboxMaintenanceTest, RejectsReentrantMaintenanceAndRetries) {
    using Clock = ManagedRuntime::MaintenanceClock;
    using namespace std::chrono_literals;
    struct RecursiveSandbox : Sandbox {
        using Sandbox::Sandbox;
        bool recurse = true;
        int sweeps = 0;
        std::size_t sweep_shared_strings() override {
            ++sweeps;
            if (recurse)
                maintain(Clock::time_point{} + 1s);
            return Sandbox::sweep_shared_strings();
        }
    } sandbox(".");
    sandbox.configure_maintenance({std::nullopt, 1s, std::nullopt}, Clock::time_point{});
    EXPECT_THROW(sandbox.maintain(Clock::time_point{} + 1s), std::logic_error);
    sandbox.recurse = false;
    sandbox.maintain(Clock::time_point{} + 1s);
    EXPECT_EQ(sandbox.sweeps, 2);
}

TEST(SandboxMaintenanceTest, ExecutorServicesSandboxRequest) {
    using namespace std::chrono_literals;
    auto sandbox = std::make_shared<Sandbox>(".");
    auto garbage = sandbox->make_container<LpcArrayRef>(1);
    (*garbage)[0].value = garbage;
    lpcvm::Handle<LpcArray, LpcArrayRef> weak(garbage);
    garbage.reset();
    sandbox->configure_maintenance({1s, std::nullopt, std::nullopt},
                                   ManagedRuntime::MaintenanceClock::now() - 2s);
    sandbox->request_maintenance();
    const uint8_t bytecode[] = {F_RETURN, 0};
    Execution code(sandbox);
    code.with_execution_context(sandbox, bytecode, sizeof(bytecode));
    DataStack stack;
    ReturnStack control;
    EXPECT_EQ(code.execute(control, stack), 0);
    EXPECT_TRUE(weak.expired());
    EXPECT_FALSE(sandbox->maintenance_requested());
}

TEST_F(SandboxFileTest, RuntimeSearchUsesDirectoryOrderAndCanonicalPaths) {
    ManagedRuntime runtime;
    std::ofstream(root / "player.lpc") << "root";
    EXPECT_EQ(runtime.file_search("player.lpc", {root / "missing", root / "std", root}),
              std::filesystem::canonical(root / "std/player.lpc"));
    EXPECT_EQ(runtime.file_search("player.lpc", {root, root / "std"}),
              std::filesystem::canonical(root / "player.lpc"));
    EXPECT_EQ(runtime.file_search(root / "std/../player.lpc", {}),
              std::filesystem::canonical(root / "player.lpc"));
    EXPECT_FALSE(runtime.file_search("player.lpc", {}));
    EXPECT_FALSE(runtime.file_search("missing", {root}));
    EXPECT_FALSE(runtime.file_search("std", {root}));
    EXPECT_EQ(runtime.file_search("player.lpc", {root / "player.lpc", root / "std"}),
              std::filesystem::canonical(root / "std/player.lpc"));
}

TEST_F(SandboxFileTest, SandboxSearchDispatchesVirtuallyAndReturnsOpenablePaths) {
    Sandbox sandbox(root);
    ManagedRuntime& runtime = sandbox;
    std::ofstream(root / "player.lpc") << "root";
    EXPECT_EQ(runtime.file_search("player.lpc", {"missing", "/std", "/"}),
              PathType("std/player.lpc"));
    EXPECT_EQ(runtime.file_search("player.lpc", {"/", "std"}), PathType("player.lpc"));
#if !defined(_WIN32)
    EXPECT_EQ(runtime.file_search("/std/player.lpc", {}), PathType("std/player.lpc"));
#endif
    EXPECT_EQ(runtime.file_search("../player.lpc", {"std"}), PathType("player.lpc"));
    const auto found = runtime.file_search("player.lpc", {"std"});
    ASSERT_TRUE(found);
    EXPECT_TRUE(open(sandbox, found->string().c_str(), "r"));
    EXPECT_FALSE(runtime.file_search("player.lpc", {}));
    EXPECT_FALSE(runtime.file_search("missing", {"std"}));
    EXPECT_FALSE(runtime.file_search("std", {"/"}));
}

TEST_F(SandboxFileTest, SandboxSearchConfinesTraversalAndSymlinks) {
#if defined(_WIN32)
    GTEST_SKIP() << "Creating filesystem symlinks requires Windows symlink privileges";
#endif
    Sandbox sandbox(root);
    std::filesystem::create_directory_symlink(root / "std", root / "inside");
    std::filesystem::create_directory_symlink(temporary / "mudlib-other", root / "outside");
    std::filesystem::create_symlink(temporary / "mudlib-other/secret", root / "secret-link");
    std::filesystem::create_symlink(root / "missing", root / "dangling");
    EXPECT_EQ(sandbox.file_search("player.lpc", {"inside"}), PathType("std/player.lpc"));
    EXPECT_FALSE(sandbox.file_search("dangling", {"/"}));
    for (const char* name : {"../mudlib-other/secret", "/../mudlib-other/secret",
                             "outside/secret", "secret-link"}) {
        try {
            sandbox.file_search(name, {"/"});
            FAIL() << name;
        } catch (const std::filesystem::filesystem_error& error) {
            EXPECT_EQ(error.code(), std::errc::permission_denied);
        }
    }
    EXPECT_THROW(sandbox.file_search("secret", {"../mudlib-other", "std"}),
                 std::filesystem::filesystem_error);
    std::filesystem::create_directory_symlink(root, temporary / "root-link");
    Sandbox linked(temporary / "root-link");
    EXPECT_EQ(linked.file_search("player.lpc", {"std"}), PathType("std/player.lpc"));
}

TEST_F(SandboxFileTest, FileSearchRejectsInvalidNamesAndDirectories) {
    ManagedRuntime runtime;
    Sandbox sandbox(root);
    for (ManagedRuntime* fabric : {&runtime, static_cast<ManagedRuntime*>(&sandbox)}) {
        EXPECT_THROW(fabric->file_search("", {root}), std::invalid_argument);
        EXPECT_THROW(fabric->file_search(std::string("player.lpc\0extra", 16), {root}),
                     std::invalid_argument);
        EXPECT_THROW(fabric->file_search("player.lpc", {std::string("std\0extra", 9)}),
                     std::invalid_argument);
    }
}

TEST_F(SandboxFileTest, ReadsMudlibRelativeAndAbsolutePaths) {
    Sandbox sandbox(root);
    for (const char* path : {"std/player.lpc", "/std/player.lpc",
                             "std/../std/player.lpc"}) {
        auto file = open(sandbox, path, "r");
        ASSERT_TRUE(file) << path;
        EXPECT_EQ(std::fgetc(file.get()), 'i');
    }
}

TEST_F(SandboxFileTest, WritesAppendsAndUpdatesExistingFiles) {
    Sandbox sandbox(root);
    std::ofstream(root / "std/new.txt") << "old contents";
    {
        auto file = open(sandbox, "/std/new.txt", "w");
        ASSERT_TRUE(file);
        EXPECT_GE(std::fputs("abc", file.get()), 0);
    }
    {
        auto file = open(sandbox, "std/new.txt", "a");
        ASSERT_TRUE(file);
        EXPECT_GE(std::fputs("d", file.get()), 0);
    }
    {
        auto file = open(sandbox, "std/new.txt", "r+");
        ASSERT_TRUE(file);
        EXPECT_EQ(std::fgetc(file.get()), 'a');
        EXPECT_EQ(std::fseek(file.get(), 0, SEEK_SET), 0);
        EXPECT_NE(std::fputc('z', file.get()), EOF);
    }
    std::ifstream file(root / "std/new.txt");
    std::string contents;
    file >> contents;
    EXPECT_EQ(contents, "zbcd");
}

TEST_F(SandboxFileTest, RejectsTraversalForReadsAndWrites) {
    Sandbox sandbox(root);
    for (const char* path : {"../mudlib-other/secret", "/../mudlib-other/secret",
                             "std/../../mudlib-other/secret"}) {
        EXPECT_FALSE(open(sandbox, path, "r")) << path;
        EXPECT_FALSE(open(sandbox, path, "w")) << path;
    }
    EXPECT_FALSE(open(sandbox, "../mudlib-other/new.txt", "w"));
    EXPECT_FALSE(std::filesystem::exists(temporary / "mudlib-other/new.txt"));
    EXPECT_EQ(std::filesystem::file_size(temporary / "mudlib-other/secret"), 6);
}

TEST_F(SandboxFileTest, ChecksSymlinkTargetsIncludingNewFiles) {
#if defined(_WIN32)
    GTEST_SKIP() << "Creating filesystem symlinks requires Windows symlink privileges";
#endif
    Sandbox sandbox(root);
    std::filesystem::create_directory_symlink(root / "std", root / "inside");
    std::filesystem::create_directory_symlink(temporary / "mudlib-other", root / "outside");
    std::filesystem::create_symlink(temporary / "mudlib-other/secret", root / "secret-link");
    std::filesystem::create_symlink(temporary / "mudlib-other/missing", root / "dangling");
    EXPECT_TRUE(open(sandbox, "inside/player.lpc", "r"));
    EXPECT_FALSE(open(sandbox, "inside/new.txt", "w"));
    EXPECT_FALSE(open(sandbox, "outside/secret", "r"));
    EXPECT_FALSE(open(sandbox, "outside/new.txt", "w"));
    EXPECT_FALSE(open(sandbox, "secret-link", "w"));
    EXPECT_FALSE(open(sandbox, "dangling", "w"));
    EXPECT_FALSE(std::filesystem::exists(temporary / "mudlib-other/missing"));
    EXPECT_FALSE(std::filesystem::exists(temporary / "mudlib-other/new.txt"));
    EXPECT_EQ(std::filesystem::file_size(temporary / "mudlib-other/secret"), 6);
}

TEST_F(SandboxFileTest, FailsForInvalidInputsAndMissingFiles) {
    Sandbox sandbox(root);
    EXPECT_FALSE(open(sandbox, nullptr, "r"));
    EXPECT_FALSE(open(sandbox, "", "r"));
    EXPECT_FALSE(open(sandbox, "std/player.lpc", nullptr));
    EXPECT_FALSE(open(sandbox, "std/player.lpc", ""));
    EXPECT_FALSE(open(sandbox, "missing", "r"));
    EXPECT_FALSE(open(sandbox, "missing/child", "w"));
    Sandbox missing(temporary / "missing");
    EXPECT_FALSE(open(missing, "file", "w"));
}

TEST_F(SandboxFileTest, RequiresExistingFilesForEveryMode) {
    Sandbox sandbox(root);
    for (const char* mode : {"r", "w", "a", "r+", "w+", "a+"}) {
        errno = 0;
        EXPECT_FALSE(open(sandbox, "std/missing", mode)) << mode;
        EXPECT_EQ(errno, ENOENT);
        EXPECT_FALSE(std::filesystem::exists(root / "std/missing"));
    }
}

TEST_F(SandboxFileTest, FindsObjectsOnlyByExactName) {
    auto sandbox = std::make_shared<Sandbox>(root);
    auto object = sandbox->load_object("std/player.lpc");
    ASSERT_TRUE(object);
#if !defined(_WIN32)
    std::filesystem::create_directory_symlink(root / "std", root / "inside");
#endif
    EXPECT_EQ(sandbox->find_object("std/player"), object);
#if !defined(_WIN32)
    EXPECT_FALSE(sandbox->find_object("inside/player"));
#endif
    for (const char* name : {"/std/player", "std/player.lpc", "./std/player",
                             "std/../std/player", ""}) {
        EXPECT_FALSE(sandbox->find_object(name)) << name;
    }
    auto clone = sandbox->clone_object(object);
    auto clone_ref = clone.lock();
    ASSERT_TRUE(clone_ref);
    const auto clone_name = std::string((*clone_ref)->name());
    EXPECT_EQ(sandbox->find_object(clone_name), clone);
    EXPECT_FALSE(sandbox->find_object("/" + clone_name));

    // Neither successful lookups nor misses depend on the filesystem.
    std::filesystem::remove_all(root);
    EXPECT_EQ(sandbox->find_object("std/player"), object);
    EXPECT_EQ(sandbox->find_object(clone_name), clone);
    EXPECT_FALSE(sandbox->find_object("missing"));
    EXPECT_FALSE(sandbox->find_object("../outside"));
}

TEST_F(SandboxFileTest, FindsObjectUsingNonNullTerminatedStringView) {
    auto sandbox = std::make_shared<Sandbox>(root);
    auto object = sandbox->load_object("std/player.lpc");
    ASSERT_TRUE(object);
    const std::string name = "std/player.lpc-extra";
    EXPECT_EQ(sandbox->find_object(std::string_view(name.data(), 10)), object);
    EXPECT_FALSE(sandbox->find_object(std::string_view(name.data(), 14)));
}

TEST_F(SandboxFileTest, ObjectKeysAreRelativeToEachMudlibRoot) {
    const auto other_root = temporary / "other-root";
    std::filesystem::create_directories(other_root / "std");
    std::ofstream(other_root / "std/player.lpc") << "int y;\n";
#if !defined(_WIN32)
    // A symlink root must also be stripped from the object name.
    std::filesystem::create_directory_symlink(root, temporary / "root-link");
    for (const auto& mudlib : {root, other_root, temporary / "root-link"}) {
#else
    for (const auto& mudlib : {root, other_root}) {
#endif
        auto sandbox = std::make_shared<Sandbox>(mudlib);
        auto object = sandbox->load_object("/std/../std/player.lpc");
        auto object_ref = object.lock();
        ASSERT_TRUE(object_ref);
        EXPECT_EQ((*object_ref)->name(), "std/player");
        ASSERT_EQ(sandbox->objects().size(), 1u);
        EXPECT_EQ(sandbox->objects().begin()->first, "std/player");
        EXPECT_EQ(sandbox->find_object((*object_ref)->name()), object);
        sandbox->destruct_object(object);
        EXPECT_TRUE(sandbox->objects().empty());
    }
}

TEST_F(SandboxFileTest, StripsSourceExtensionAndPreservesCloneSuffix) {
    auto sandbox = std::make_shared<Sandbox>(root);
    std::filesystem::create_directory(root / "dir.with.dots");
    for (const char* filename : {"player.lpc", "player.test.lpc", "noextension"}) {
        const auto source = PathType("dir.with.dots") / filename;
        std::ofstream(root / source) << "int x;\n";
        auto key = source;
        key.replace_extension();
        auto object = sandbox->load_object(source);
        auto object_ref = object.lock();
        ASSERT_TRUE(object_ref);
        EXPECT_EQ((*object_ref)->name(), key.generic_string());
        EXPECT_EQ(sandbox->find_object(key.generic_string()), object);
        auto clone = sandbox->clone_object(object);
        auto clone_ref = clone.lock();
        ASSERT_TRUE(clone_ref);
        const auto clone_name = std::string((*clone_ref)->name());
        ASSERT_EQ(clone_name.find(key.generic_string() + "#"), 0u);
        EXPECT_EQ(sandbox->find_object(clone_name), clone);
        std::filesystem::remove(root / source);
        EXPECT_EQ(sandbox->find_object(key.generic_string()), object);
        sandbox->destruct_object(clone);
        EXPECT_FALSE(sandbox->find_object(clone_name));
    }
}

TEST_F(SandboxFileTest, UnknownObjectNamesReturnEmptyHandles) {
    Sandbox sandbox(root);
#if !defined(_WIN32)
    std::filesystem::create_directory_symlink(temporary / "mudlib-other", root / "outside");
#endif
    for (const char* path : {"../mudlib-other/secret", "../mudlib-other/missing/child",
                             "missing/../../mudlib-other/secret"}) {
        EXPECT_FALSE(sandbox.find_object(path)) << path;
    }
#if !defined(_WIN32)
    for (const char* path : {"outside/secret", "outside/missing/child"})
        EXPECT_FALSE(sandbox.find_object(path)) << path;
    errno = 0;
    EXPECT_FALSE(open(sandbox, "outside/secret", "r"));
    EXPECT_NE(errno, 0);
#endif
}

TEST_F(SandboxFileTest, LoadObjectUsesMudlibRoot) {
    auto sandbox = std::make_shared<Sandbox>(root);
    EXPECT_TRUE(sandbox->load_object("/std/player.lpc"));
    EXPECT_THROW(sandbox->load_object("../mudlib-other/secret"), std::runtime_error);
}

TEST_F(SandboxFileTest, LoadsInheritanceAndRejectsLoadingCycles) {
    std::ofstream(root / "std/base.lpc") <<
        "int f() { return 1; } int run() { return f(); } "
        "int dynamic_run() { return self->f(); }";
    std::ofstream(root / "std/player.lpc") <<
        "inherit \"/std/base\"; int f() { return 2; }";
    auto sandbox = std::make_shared<Sandbox>(root);
    auto object = sandbox->load_object("std/player.lpc").lock();
    ASSERT_TRUE(object);
    for (const auto& [method, expected] : {std::pair{"run", 1u}, {"dynamic_run", 2u}}) {
        auto name = sandbox->make_shared_string(method);
        DataStack stack;
        ReturnStack control;
        ASSERT_EQ((*object)->call_method(&*name, &stack, &control, 0), 1);
        EXPECT_EQ(std::get<uint32_t>(stack.top()), expected);
        EXPECT_TRUE(control.empty());
    }
    std::ofstream(root / "std/a.lpc") << "inherit \"/std/b\";";
    std::ofstream(root / "std/b.lpc") << "inherit \"/std/a\";";
    EXPECT_FALSE(sandbox->load_object("std/a.lpc"));
    // Failed recursive loading must release its in-progress markers.
    std::ofstream(root / "std/b.lpc") << "int f() { return 3; }";
    EXPECT_TRUE(sandbox->load_object("std/a.lpc"));
}

TEST_F(SandboxFileTest, LoadedAndClonedObjectsObserveSharedFabric) {
    std::weak_ptr<ManagedRuntime> lifetime;
    lpcvm::ObjectRef blueprint;
    lpcvm::ObjectRef clone;
    {
        auto sandbox = std::make_shared<Sandbox>(root);
        lifetime = sandbox;
        auto handle = sandbox->load_object("std/player.lpc");
        ASSERT_TRUE(handle.lock().has_value());
        blueprint = *handle.lock();
        auto clone_handle = sandbox->clone_object(handle);
        ASSERT_TRUE(clone_handle.lock().has_value());
        clone = *clone_handle.lock();

        auto* blueprint_lpc = dynamic_cast<LpcObject*>(&*blueprint);
        auto* clone_lpc = dynamic_cast<LpcObject*>(&*clone);
        ASSERT_NE(blueprint_lpc, nullptr);
        ASSERT_NE(clone_lpc, nullptr);

        EXPECT_EQ(blueprint->retain_fabric(), sandbox);
        EXPECT_EQ(clone->retain_fabric(), sandbox);
        EXPECT_NE(blueprint_lpc, clone_lpc);
        EXPECT_EQ(blueprint_lpc->program(), clone_lpc->program());
    }
    EXPECT_TRUE(lifetime.expired());
    EXPECT_FALSE(blueprint->retain_fabric());
    EXPECT_FALSE(clone->retain_fabric());
}

TEST_F(SandboxFileTest, ObjectLoadingAndCloningRequireSharedOwnership) {
    Sandbox borrowed(root);
    EXPECT_THROW(borrowed.load_object("std/player.lpc"), std::bad_weak_ptr);
    auto sandbox = std::make_shared<Sandbox>(root);
    auto handle = sandbox->load_object("std/player.lpc");
    ASSERT_TRUE(handle);
    EXPECT_THROW(borrowed.clone_object(handle), std::bad_weak_ptr);
    EXPECT_TRUE(borrowed.objects().empty());
}

TEST(VmSandboxTest, LoadObject) {
    auto sandbox = std::make_shared<Sandbox>(std::filesystem::current_path());
    // create a LPC file for testing
    std::ofstream file("example.lpc");
    file << "int x;\n";
    file.close();
    auto obj = sandbox->load_object("example.lpc");
    EXPECT_TRUE(obj);
    std::filesystem::remove("example.lpc");
}

TEST_F(SandboxFileTest, ModuleCallsLoadOnceAndRetainState) {
    std::ofstream(root / "std/module.lpc") <<
        "int value; int set(int n) { value = n; return value; } int get() { return value; }";
    auto sandbox = std::make_shared<Sandbox>(root);
    LpcCompiler compiler;
    compiler.use_fabric(sandbox);
    ASSERT_TRUE(compiler.parse(R"(
        mount ("std/module" => Module);
        int main() {
            Module::set(42);
            mount ("std/module" => Local);
            using (Local) return ::get();
        }

    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    EXPECT_TRUE(sandbox->find_object("std/module").expired());
    Execution entry(sandbox);
    ASSERT_TRUE(program->lookup_method("main", &entry));
    DataStack stack;
    ReturnStack control;
    ASSERT_EQ(entry.execute(control, stack), 1);
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 42u);
    EXPECT_FALSE(sandbox->find_object("std/module").expired());
    EXPECT_TRUE(control.empty());

    LpcCompiler policy;
    policy.use_fabric(sandbox);
    ASSERT_TRUE(policy.parse(R"(
        string resource_mount(string name, string source, object requester) { return name; }
        int object_load(string name, string source, object requester) { return 0; }
    )"));
    auto policy_program = policy.generate_code();
    ASSERT_NE(policy_program, nullptr);
    sandbox->set_master(LpcObject::create(sandbox, "master", policy_program).lock());
    stack.pop();
    // The denying load hook does not prevent reuse of an existing module.
    ASSERT_EQ(entry.execute(control, stack), 1);
    sandbox->destruct_object(sandbox->find_object("std/module"));
    stack.pop();
    EXPECT_THROW(entry.execute(control, stack), std::runtime_error);
    EXPECT_TRUE(sandbox->find_object("std/module").expired());
}

TEST_F(SandboxFileTest, PrivateCreateRunsOnLoadButPreventsCloning) {
    std::ofstream(root / "std/player.lpc") <<
        "int created; private void create() { created = 1; } "
        "int count() { return created; }";
    auto sandbox = std::make_shared<Sandbox>(root);
    ObjectRef blueprint;
    ASSERT_EQ(apply_object_load(*sandbox, blueprint, "std/player", "caller.lpc", {}),
              LPCVM_APPLY_SUCCESS);
    ASSERT_TRUE(blueprint);

    const auto count_name = sandbox->make_shared_string("count");
    DataStack stack;
    ReturnStack control;
    ASSERT_EQ(blueprint->call_method(&*count_name, &stack, &control, 0), 1);
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 1u);
    stack.pop();

    LpcCompiler compiler;
    compiler.use_fabric(sandbox);
    ASSERT_TRUE(compiler.parse(R"(
        mount ("std/" => Package);
        object make() { return new(Package::player); }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    Execution entry(sandbox);
    ASSERT_TRUE(program->lookup_method("make", &entry));
    EXPECT_THROW(entry.execute(control, stack), std::runtime_error);
    EXPECT_TRUE(sandbox->find_object("std/player#1").expired());

    DataStack verify_stack;
    ReturnStack verify_control;
    ASSERT_EQ(blueprint->call_method(&*count_name, &verify_stack, &verify_control, 0), 1);
    EXPECT_EQ(std::get<uint32_t>(verify_stack.top()), 1u);

    std::ofstream(root / "std/broken.lpc") << "int create() { return 1 / 0; }";
    ObjectRef broken;
    EXPECT_THROW(apply_object_load(*sandbox, broken, "std/broken", "caller.lpc", {}),
                 std::runtime_error);
    EXPECT_TRUE(sandbox->find_object("std/broken").expired());
}

TEST_F(SandboxFileTest, PackageNewClonesAndInitializesOwnGlobals) {
    std::ofstream(root / "std/base.lpc") << "int inherited; int parent() { return inherited; }";
    std::ofstream(root / "std/player.lpc") <<
        "inherit \"/std/base\"; int first; string label; int last; "
        "int create(int initial, ...args) { first = initial; label = args[\"label\"]; "
        "last = args[\"last\"]; return 0; } "
        "int get() { return first + last; } string text() { return label; }";
    // The source must win over an extensionless file with the same name.
    std::ofstream(root / "std/player") << "int wrong() { return 1; }";
    auto sandbox = std::make_shared<Sandbox>(root);
    LpcCompiler compiler;
    compiler.use_fabric(sandbox);
    ASSERT_TRUE(compiler.parse(R"(
        mount ("/std/" => Package);
        object make() { return new(Package::player){ 7, label = "a" + "b", last = 9 }; }
        object local() {
            mount ("std/" => Local);
            using (Local) return new(::player){ 3, last = 2, label = "c" };
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr) << (compiler.messages().empty() ? "" : compiler.messages().back().text);
    auto call = [&](const char* method) {
        Execution entry(sandbox);
        EXPECT_TRUE(program->lookup_method(method, &entry));
        DataStack stack;
        ReturnStack control;
        EXPECT_EQ(entry.execute(control, stack), 1);
        EXPECT_TRUE(control.empty());
        return std::get<ObjectHandle>(stack.top());
    };
    const auto first = call("make");
    const auto second = call("local");
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    EXPECT_FALSE(first == second);
    const auto blueprint = sandbox->find_object("std/player").lock();
    ASSERT_TRUE(blueprint);
    const auto first_ref = first.lock();
    const auto second_ref = second.lock();
    auto* a = dynamic_cast<LpcObject*>(&**first_ref);
    auto* b = dynamic_cast<LpcObject*>(&**second_ref);
    auto* base = dynamic_cast<LpcObject*>(&**blueprint);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_NE(base, nullptr);
    EXPECT_EQ(a->program(), b->program());
    EXPECT_EQ(a->program(), base->program());
    EXPECT_EQ(std::get<uint32_t>(a->variable_at(0).value), 7u);
    EXPECT_EQ(std::get<LpcStringRef>(a->variable_at(1).value)->view(), "ab");
    EXPECT_EQ(std::get<uint32_t>(a->variable_at(2).value), 9u);
    EXPECT_EQ(std::get<uint32_t>(b->variable_at(0).value), 3u);
    EXPECT_EQ(std::get<uint32_t>(b->variable_at(2).value), 2u);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(a->variable_at(3).value));
    EXPECT_TRUE(std::holds_alternative<std::monostate>(base->variable_at(0).value));
}

TEST_F(SandboxFileTest, NewUsesInheritedOrImplicitCreateAfterDeclarationInitializers) {
    std::ofstream(root / "std/base.lpc") <<
        "int value = 3; int create(int n, ...args) { value = n; return 0; } "
        "int get() { return value; }";
    std::ofstream(root / "std/child.lpc") <<
        "inherit \"/std/base\"; int before = self->get(); "
        "int initial_value() { return before; }";
    std::ofstream(root / "std/implicit.lpc") <<
        "int value = 8; int get() { return value; }";
    auto sandbox = std::make_shared<Sandbox>(root);
    LpcCompiler compiler;
    compiler.use_fabric(sandbox);
    ASSERT_TRUE(compiler.parse(R"(
        mount ("/std/" => Package);
        int main() {
            object child = new(Package::child){ 7, extra = 9 };
            object implicit = new(Package::implicit){ 12, ignored = 4 };
            return child->initial_value() * 100 + child->get() * 10 + implicit->get();
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    Execution entry(sandbox);
    ASSERT_TRUE(program->lookup_method("main", &entry));
    DataStack stack;
    ReturnStack control;
    ASSERT_EQ(entry.execute(control, stack), 1);
    EXPECT_EQ(std::get<uint32_t>(stack.top()), 378u);
}

TEST_F(SandboxFileTest, PackageInitializersNormalizeStatuses) {
    std::ofstream(root / "std/player.lpc") <<
        "public status ready = 1; int count; public status seen; "
        "int create(...args) { ready = args[\"ready\"]; count = args[\"count\"]; "
        "seen = args[\"seen\"]; return 0; } "
        "int get_count() { return count; }";
    auto sandbox = std::make_shared<Sandbox>(root);
    LpcCompiler compiler;
    compiler.use_fabric(sandbox);
    ASSERT_TRUE(compiler.parse(R"(
        mount ("std/" => Package);
        int main() {
            object a = new(Package::player){ ready = 1, count = 0, seen = 0 };
            object b = new(Package::player){ ready = 0, count = 0, seen = 0 };
            object c = new(Package::player){ ready = "yes", count = 0, seen = 0 };
            object d = new(Package::player){ ready = 0, count = 7, seen = "yes" };
            return a->ready + b->ready * 2 + c->ready * 4
                + d->ready * 8 + d->seen * 16 + d->get_count() * 32;
        }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    Execution entry(sandbox);
    ASSERT_TRUE(program->lookup_method("main", &entry));
    DataStack stack;
    ReturnStack control;
    ASSERT_EQ(entry.execute(control, stack), 1);
    EXPECT_EQ(std::get<int64_t>(stack.top()), 245);
}

TEST_F(SandboxFileTest, StatusQueryLoadsLpcModule) {
    std::ofstream(root / "std/module.lpc") << "public status ready = 1;";
    auto sandbox = std::make_shared<Sandbox>(root);
    LpcCompiler compiler;
    compiler.use_fabric(sandbox);
    ASSERT_TRUE(compiler.parse(R"(
        mount ("std/module" => Module);
        int main() { return Module::ready; }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    EXPECT_TRUE(sandbox->find_object("std/module").expired());
    Execution entry(sandbox);
    ASSERT_TRUE(program->lookup_method("main", &entry));
    DataStack stack;
    ReturnStack control;
    ASSERT_EQ(entry.execute(control, stack), 1);
    EXPECT_EQ(std::get<int32_t>(stack.top()), 1);
    EXPECT_FALSE(sandbox->find_object("std/module").expired());
}

TEST_F(SandboxFileTest, PackageNewRejectsInvalidInputsAndHonorsLoadPolicy) {
    std::ofstream(root / "std/player.lpc") << "int first; int second;";
    auto sandbox = std::make_shared<Sandbox>(root);
    LpcCompiler compiler;
    compiler.use_fabric(sandbox);
    compiler.set_filename("caller.lpc");
    ASSERT_TRUE(compiler.parse(R"(
        mount ("std/" => Package);
        mount ("std/player" => NotPackage);
        object missing() { return new(Package::missing); }
        object wrong() { return new(NotPackage::player); }
        object extra() { return new(Package::player){1, 2, 3}; }
        object unknown() { return new(Package::player){missing = 1}; }
        object denied() { return new(Package::player); }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    auto run = [&](const char* method) {
        Execution entry(sandbox);
        EXPECT_TRUE(program->lookup_method(method, &entry));
        DataStack stack;
        ReturnStack control;
        return entry.execute(control, stack);
    };
    for (const char* method : {"missing", "wrong", "extra", "unknown"}) {
        SCOPED_TRACE(method);
        EXPECT_THROW(run(method), std::runtime_error);
    }
    std::size_t clone_count = 0;
    for (const auto& [name, object] : sandbox->objects())
        clone_count += name.find('#') != std::string_view::npos;
    EXPECT_EQ(clone_count, 0u);
    sandbox->destruct_object(sandbox->find_object("std/player"));
    LpcCompiler policy;
    policy.use_fabric(sandbox);
    ASSERT_TRUE(policy.parse(R"(
        int object_load(string name, string source, object requester) { return 0; }
    )"));
    auto policy_program = policy.generate_code();
    ASSERT_NE(policy_program, nullptr);
    sandbox->set_master(LpcObject::create(sandbox, "master", policy_program).lock());
    EXPECT_THROW(run("denied"), std::runtime_error);
    EXPECT_FALSE(sandbox->find_object("std/player"));
}

TEST_F(SandboxFileTest, PackageNewUsesMappedMountAndLoadPolicyOnce) {
    std::ofstream(root / "std/player.lpc") << "int value; int create() { return 0; }";
    auto sandbox = std::make_shared<Sandbox>(root);
    struct Policy : NativeModule {
        using NativeModule::NativeModule;
        int mounts = 0;
        int loads = 0;
    };
    auto master = lpcvm::create_shared<Policy>(sandbox);
    SymbolSignature signature{};
    signature.b.is_function = 1;
    signature.b.num_formal_params = 3;
    signature.b.data_type = T_STRING;
    master->add_method("resource_mount", signature,
        [](NativeModule* module, DataStack* stack, ReturnStack*, int count) {
            ++static_cast<Policy*>(module)->mounts;
            EXPECT_EQ(stack->string_at(0), "requested");
            EXPECT_EQ(stack->string_at(1), "caller.lpc");
            auto requester = std::get<ObjectHandle>((*stack)[2]).lock();
            EXPECT_TRUE(requester);
            stack->pop_n(count);
            stack->push_temp_string("/std/");
            return 1;
        });
    signature.b.data_type = T_INT;
    master->add_method("object_load", signature,
        [](NativeModule* module, DataStack* stack, ReturnStack*, int count) {
            ++static_cast<Policy*>(module)->loads;
            EXPECT_EQ(stack->string_at(0), "std/player");
            EXPECT_EQ(stack->string_at(1), "caller.lpc");
            auto requester = std::get<ObjectHandle>((*stack)[2]).lock();
            EXPECT_TRUE(requester);
            stack->pop_n(count);
            stack->push(int32_t{1});
            return 1;
        });
    master->finalize_methods();
    sandbox->set_master(master);
    LpcCompiler compiler;
    compiler.use_fabric(sandbox);
    compiler.set_filename("caller.lpc");
    ASSERT_TRUE(compiler.parse(R"(
        object make() { mount ("requested" => Package); return new(Package::player); }
    )"));
    auto program = compiler.generate_code();
    ASSERT_NE(program, nullptr);
    const auto caller = LpcObject::create(sandbox, "caller", program).lock();
    ASSERT_TRUE(caller);
    const auto method = sandbox->make_shared_string("make");
    for (int i = 0; i < 2; ++i) {
        DataStack stack;
        ReturnStack control;
        ASSERT_EQ((*caller)->call_method(&*method, &stack, &control, 0), 1);
        EXPECT_TRUE(std::get<ObjectHandle>(stack.top()));
    }
    EXPECT_EQ(master->mounts, 2);
    EXPECT_EQ(master->loads, 1);
}
