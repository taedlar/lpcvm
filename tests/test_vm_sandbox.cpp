// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "config.hpp"
#include "vm_sandbox.hpp"
#include "vm_executor.hpp"
#include "lpc_compiler.hpp"
#include "object_class.hpp"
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
    EXPECT_EQ(runtime.file_search("/std/player.lpc", {}), PathType("std/player.lpc"));
    EXPECT_EQ(runtime.file_search("../player.lpc", {"std"}), PathType("player.lpc"));
    const auto found = runtime.file_search("player.lpc", {"std"});
    ASSERT_TRUE(found);
    EXPECT_TRUE(open(sandbox, found->string().c_str(), "r"));
    EXPECT_FALSE(runtime.file_search("player.lpc", {}));
    EXPECT_FALSE(runtime.file_search("missing", {"std"}));
    EXPECT_FALSE(runtime.file_search("std", {"/"}));
}

TEST_F(SandboxFileTest, SandboxSearchConfinesTraversalAndSymlinks) {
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
    std::filesystem::create_directory_symlink(root / "std", root / "inside");
    EXPECT_EQ(sandbox->find_object("std/player"), object);
    for (const char* name : {"/std/player", "std/player.lpc", "./std/player",
                             "std/../std/player", "inside/player", ""}) {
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
    // A symlink root must also be stripped from the object name.
    std::filesystem::create_directory_symlink(root, temporary / "root-link");
    for (const auto& mudlib : {root, other_root, temporary / "root-link"}) {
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
    std::filesystem::create_directory_symlink(temporary / "mudlib-other", root / "outside");
    for (const char* path : {"../mudlib-other/secret", "../mudlib-other/missing/child",
                             "missing/../../mudlib-other/secret", "outside/secret",
                             "outside/missing/child"}) {
        EXPECT_FALSE(sandbox.find_object(path)) << path;
    }
    errno = 0;
    EXPECT_FALSE(open(sandbox, "outside/secret", "r"));
    EXPECT_EQ(errno, EACCES);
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
        EXPECT_NE(blueprint_lpc->state(), clone_lpc->state());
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
