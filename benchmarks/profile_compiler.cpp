// SPDX-License-Identifier: MIT

#include "compiler_fixtures.hpp"
#include "compiler_heap.hpp"
#include <chrono>
#include <iostream>
#include <stdexcept>

#ifdef LPC_HEAP_PROFILE
// This driver measures requested bytes. Exit-time leak scans require ptrace
// privileges in some environments and are independent of allocation tracking.
extern "C" const char* __asan_default_options() { return "detect_leaks=0"; }
#endif

namespace {
using namespace compiler_bench;

struct Calls {
    int makes = 0, finds = 0, searches = 0, opens = 0, objects = 0;
};

struct CountingRuntime final : ManagedRuntime {
    Calls calls;

    LpcStringRef make_shared_string(std::string_view value) override {
        ++calls.makes;
        return ManagedRuntime::make_shared_string(value);
    }
    std::optional<LpcStringRef> find_shared_string(std::string_view value) override {
        ++calls.finds;
        return ManagedRuntime::find_shared_string(value);
    }
    std::optional<lpcvm::PathType> file_search(const lpcvm::PathType& name,
            const std::vector<lpcvm::PathType>& paths) override {
        ++calls.searches;
        return ManagedRuntime::file_search(name, paths);
    }
    FILE* file_open(const char* path, const char* mode) override {
        ++calls.opens;
        return ManagedRuntime::file_open(path, mode);
    }
    lpcvm::ObjectHandle find_object(std::string_view name) override {
        ++calls.objects;
        return ManagedRuntime::find_object(name);
    }
};

std::shared_ptr<ObjectClass> compile(LpcCompiler& compiler,
        const std::shared_ptr<ManagedRuntime>& fabric, const Source& source) {
    configure(compiler, fabric);
    auto program = compiler.parse(source.text) ? compiler.generate_code() : nullptr;
    if (!program || has_diagnostics(compiler) || !program->bytecode_size())
        throw std::runtime_error(compiler.messages().empty() ? "Compilation failed" :
            compiler.messages().back().text);
    return program;
}

struct Snapshot {
    std::int64_t heap;
    std::int64_t strings;
};

enum class Mode { Fresh, Reused, Control, Same, Changing };

void profile(Workload workload, int copies, Mode mode, int loads) {
    auto source = load_source(workload, copies);
    if (source.text.empty())
        throw std::runtime_error(std::string("Invalid fixture: ") + workload.file);

    CodeSize expected{};
    {
        auto plain = std::make_shared<ManagedRuntime>();
        if (!prepare_dependencies(source, plain))
            throw std::runtime_error("Cannot prepare dependencies");
        LpcCompiler compiler;
        auto program = compile(compiler, plain, source);
        if (!valid_dependencies(source, *program))
            throw std::runtime_error("Unexpected class dependencies");
        for (const auto& method : source.methods)
            if (!program->lookup_method(method, nullptr))
                throw std::runtime_error("Missing method: " + method);
        expected = measure(*program);
    }

    auto fabric = std::make_shared<CountingRuntime>();
    if (!prepare_dependencies(source, fabric))
        throw std::runtime_error("Cannot prepare dependencies");
    const auto dependency_strings = static_cast<std::int64_t>(fabric->shared_string_allocation_size());
    if (mode == Mode::Reused || mode == Mode::Control) {
        LpcCompiler compiler;
        compile(compiler, fabric, source);
    }
    fabric->calls = {};
    const auto baseline = static_cast<std::int64_t>(fabric->shared_string_allocation_size());
    Heap heap;
    auto snapshot = [&] {
        return Snapshot{heap.live,
            static_cast<std::int64_t>(fabric->shared_string_allocation_size()) - baseline};
    };
    Snapshot compiled{}, retained{};
    if (mode == Mode::Changing && source.text.find("room000") == std::string::npos)
        throw std::runtime_error("Missing room literal");
    HeapWindow window(heap);
    for (int i = 0; i < loads; ++i) {
        // Change both occurrences in place, keeping input size and method fixed.
        if (mode == Mode::Changing) {
            for (auto pos = source.text.find("room"); pos != std::string::npos;
                 pos = source.text.find("room", pos + 7)) {
                source.text.at(pos + 5) = '0' + i / 10;
                source.text.at(pos + 6) = '0' + i % 10;
            }
        }
        std::shared_ptr<ObjectClass> program;
        {
            LpcCompiler compiler;
            program = compile(compiler, fabric, source);
            compiled = snapshot();
            if (measure(*program) != expected)
                throw std::runtime_error("Instrumented code size mismatch");
        }
        retained = snapshot();
    }
    const auto unloaded = snapshot();
#ifdef LPC_HEAP_PROFILE
    const auto totals = heap;
#else
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
#endif
    const auto swept = fabric->sweep_shared_strings();
#ifndef LPC_HEAP_PROFILE
    const auto elapsed = Clock::now() - start;
#endif
    const auto clean = snapshot();
    window.stop();

    if (unloaded.strings - clean.strings != static_cast<std::int64_t>(swept) ||
            clean.strings != dependency_strings - baseline)
        throw std::runtime_error("Unexpected string retention after sweep");
    if ((mode == Mode::Reused && unloaded.strings != 0) ||
            (mode == Mode::Fresh && unloaded.strings <= 0))
        throw std::runtime_error("Unexpected shared-string growth");
    const auto& calls = fabric->calls;
    const bool needs_object = workload.parent_file || source.mount != Mount::None;
    const bool includes = std::string_view(workload.name) == "Includes";
    if (loads && (!calls.makes || (needs_object && !calls.objects) ||
            (includes && (!calls.searches || !calls.opens))))
        throw std::runtime_error("Missing fabric calls");

    constexpr const char* modes[] = {"Fresh", "Reused", "Control", "Same", "Changing"};
    std::cout << workload.name << ',' << copies << ',' << modes[static_cast<int>(mode)]
        << ',' << loads << ',' << source.text.size() << ',' << (loads ? expected.bytes : 0)
        << ',' << expected.parent_bytes << ',' << (loads ? expected.bytes + expected.parent_bytes : expected.parent_bytes);
#ifdef LPC_HEAP_PROFILE
    if (loads && (totals.peak <= 0 || totals.allocated < totals.peak || totals.count <= 0))
        throw std::runtime_error("Invalid allocation totals");
    std::cout << ',' << totals.count << ',' << totals.allocated << ',' << totals.peak
        << ',' << compiled.heap << ',' << retained.heap << ',' << unloaded.heap << ',' << clean.heap;
#else
    std::cout << ',' << std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
#endif
    std::cout << ',' << (loads ? source.native_imports() : 0)
        << ',' << calls.makes << ',' << calls.finds << ',' << calls.searches
        << ',' << calls.opens << ',' << calls.objects << ',' << baseline
        << ',' << compiled.strings << ',' << retained.strings << ',' << unloaded.strings
        << ',' << clean.strings << ',' << swept << '\n';
}
} // namespace

int main() try {
#ifdef LPC_HEAP_PROFILE
    verify_hooks();
#endif
    std::cout << "case,copies,mode,loads,source_bytes,bytecode_bytes,parent_bytecode_bytes,combined_bytecode_bytes,"
#ifdef LPC_HEAP_PROFILE
        "allocations,allocated_bytes,peak_bytes,compiled_bytes,retained_bytes,unloaded_bytes,clean_bytes,"
#else
        "sweep_ns,"
#endif
        "native_imports,make_string,find_string,file_search,file_open,find_object,baseline_strings,"
        "compiled_strings,retained_strings,unloaded_strings,clean_strings,swept_bytes\n";
    for (auto workload : workloads) {
        for (int copies : scales) {
            for (auto mode : {Mode::Fresh, Mode::Reused, Mode::Control})
                profile(workload, copies, mode, mode == Mode::Control ? 0 : 1);
            if (std::string_view(workload.name) == "Minimal")
                break;
        }
        if (std::string_view(workload.name) == "RepeatedStrings")
            for (int loads : {1, 10, 100})
                for (auto mode : {Mode::Same, Mode::Changing})
                    profile(workload, 1, mode, loads);
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
