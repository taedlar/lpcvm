// SPDX-License-Identifier: MIT

#pragma once

#include "config.hpp"
#include "lpc_compiler.hpp"
#include "object_class.hpp"
#include "native_module.hpp"
#include <spdlog/spdlog.h>
#include <algorithm>
#include <array>
#include <filesystem>
#include <iterator>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace compiler_bench {

inline const std::filesystem::path fixtures{LPC_FIXTURE_DIR};

enum class Mount { None, Unaliased, Aliased };

struct Workload {
    const char* name;
    const char* file;
    bool has_score = false;
    bool unique_rooms = false;
    Mount mount = Mount::None;
    bool distinct_methods = false;
    const char* parent_file = nullptr;
};

inline constexpr Workload workloads[] = {
    {"Minimal", "minimal.lpc"},
    {"Mixed", "mixed.lpc", true},
    {"Includes", "includes.lpc", true},
    {.name = "Inheritance", .file = "inheritance.lpc", .parent_file = "score.h"},
    {.name = "NativeUnaliased", .file = "native_unaliased.lpc", .mount = Mount::Unaliased},
    {.name = "NativeAliased", .file = "native_aliased.lpc", .mount = Mount::Aliased},
    {.name = "NativeUnaliasedDistinct", .file = "native_unaliased.lpc", .mount = Mount::Unaliased,
        .distinct_methods = true},
    {.name = "NativeAliasedDistinct", .file = "native_aliased.lpc", .mount = Mount::Aliased,
        .distinct_methods = true},
    {"Macros", "macros.lpc"},
    {"Expanded", "expanded.lpc"},
    {"RepeatedStrings", "strings.lpc"},
    {"UniqueStrings", "strings.lpc", false, true},
};

inline constexpr std::array scales = {1, 16, 128};

inline std::string echo_name(int index) {
    return "echo" + std::to_string(1000 + index).substr(1);
}

struct Source {
    std::string text;
    std::vector<std::string> methods;
    std::string parent;
    Mount mount;
    int referenced_methods;

    int native_imports() const {
        return mount == Mount::Unaliased ? referenced_methods : 0;
    }
};

// Keep helper functions and directives once, then repeat the final function.
// Fixed-width suffixes keep the string workloads identical in source length.
inline Source load_source(const Workload& workload, int count) {
    std::ifstream input(fixtures / workload.file, std::ios::binary);
    std::string source(std::istreambuf_iterator<char>{input}, {});
    const auto method = source.find("work000");
    if (!input || method == std::string::npos)
        return {};
    const auto start = source.rfind('\n', method) + 1;
    Source result{source.substr(0, start), {}, {}, workload.mount,
        workload.mount == Mount::None ? 0 : (workload.distinct_methods ? count : 1)};
    if (workload.parent_file) {
        std::ifstream parent(fixtures / workload.parent_file, std::ios::binary);
        result.parent.assign(std::istreambuf_iterator<char>{parent}, {});
        if (!parent || result.parent.empty())
            return {};
    }
    if (workload.has_score)
        result.methods.emplace_back("score");
    for (int i = 0; i < count; ++i) {
        auto body = source.substr(start);
        auto suffix = std::to_string(1000 + i).substr(1);
        body.replace(method - start + 4, 3, suffix);
        if (workload.distinct_methods) {
            const auto echo = body.find("echo000");
            if (echo == std::string::npos)
                return {};
            body.replace(echo + 4, 3, suffix);
        }
        if (workload.unique_rooms) {
            for (auto pos = body.find("room000"); pos != std::string::npos;
                 pos = body.find("room000", pos + 7))
                body.replace(pos + 4, 3, suffix);
        }
        result.methods.push_back("work" + suffix);
        result.text += body;
    }
    return result;
}

struct CodeSize {
    std::size_t bytes;
    std::size_t slots;
    std::size_t strings;
    std::size_t parent_bytes;
    bool operator==(const CodeSize&) const = default;
};

inline CodeSize measure(const ObjectClass& program) {
    const auto* pool = program.const_pool();
    return {program.bytecode_size(), pool->slot_count(), pool->string_count(),
        program.num_inherits() ? program.get_inherit(0).parent->bytecode_size() : 0};
}

inline void configure(LpcCompiler& compiler, const std::shared_ptr<ManagedRuntime>& fabric) {
    compiler.use_fabric(fabric);
    compiler.use_include_directories({fixtures});
}

// parse() appends an informational message even on success.
inline bool has_diagnostics(const LpcCompiler& compiler) {
    const auto& messages = compiler.messages();
    return !messages.empty() &&
        (messages.size() != 1 || messages.front().text != "parsing succeeded");
}

// One extra export ensures even the largest workload leaves a method unused.
class BenchModule final : public NativeModule {
public:
    explicit BenchModule(const std::shared_ptr<ManagedRuntime>& fabric) : NativeModule(fabric) {
        SymbolSignature signature{};
        signature.b.is_function = 1;
        signature.b.data_type = T_INT;
        signature.b.num_formal_params = 1;
        for (int i = 0; i <= scales.back(); ++i)
            add_method(echo_name(i), signature, echo);
        finalize_methods();
    }
    std::string_view name() const override { return "bench"; }

private:
    // Leave the single argument on the stack as the result.
    static int echo(NativeModule*, lpcvm::DataStack*, lpcvm::ReturnStack*, int) { return 1; }
};

// Registration normally writes an info line to the CSV output stream.
struct QuietRegistration {
    std::shared_ptr<spdlog::logger> logger = spdlog::default_logger();
    spdlog::level::level_enum previous = logger->level();
    QuietRegistration() { logger->set_level(spdlog::level::off); }
    ~QuietRegistration() { logger->set_level(previous); }
};

inline bool prepare_dependencies(const Source& source, const std::shared_ptr<ManagedRuntime>& fabric) {
    if (source.mount != Mount::None) {
        QuietRegistration quiet;
        fabric->emplace_object(lpcvm::create_shared<BenchModule>(fabric));
    }
    if (source.parent.empty())
        return true;
    {
        LpcCompiler compiler;
        configure(compiler, fabric);
        compiler.set_filename("score");
        auto parent = compiler.parse(source.parent) ? compiler.generate_code() : nullptr;
        if (!parent || has_diagnostics(compiler) || !parent->bytecode_size() ||
                !parent->lookup_method("score", nullptr))
            return false;
        QuietRegistration quiet;
        LpcObject::create(fabric, "score", parent);
    }
    fabric->sweep_shared_strings();
    return true;
}

// export_methods() allocates a copy, so inspect imports only during preflight.
inline bool valid_dependencies(const Source& source, const ObjectClass& program) {
    if (source.mount == Mount::Aliased) {
        if (program.num_mounts() != 2 || !std::holds_alternative<std::monostate>(program.get_global_mount(0)))
            return false;
        const auto* mount = std::get_if<lpcvm::ObjectRef>(&program.get_global_mount(1));
        return mount && *mount && dynamic_cast<const BenchModule*>(&**mount);
    }
    if (source.mount == Mount::Unaliased) {
        if (program.num_mounts() != 1)
            return false;
        const auto* mount = std::get_if<lpcvm::ObjectRef>(&program.get_global_mount(0));
        if (!mount || !*mount)
            return false;
        const auto* module = dynamic_cast<const NativeModule*>(&**mount);
        if (!module)
            return false;
        auto methods = module->export_methods();
        if (methods.size() != static_cast<std::size_t>(source.referenced_methods))
            return false;
        for (int i = 0; i < source.referenced_methods; ++i) {
            const auto name = echo_name(i);
            if (std::none_of(methods.begin(), methods.end(), [&](const auto& method) {
                    return method.name->view() == name;
                }))
                return false;
        }
        return true;
    }
    if (source.parent.empty())
        return program.num_inherits() == 0;
    return program.num_inherits() == 1 && program.get_inherit(0).parent &&
        program.lookup_method("score", nullptr);
}

} // namespace compiler_bench
