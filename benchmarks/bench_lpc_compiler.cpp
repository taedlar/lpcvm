// SPDX-License-Identifier: MIT

#include "compiler_fixtures.hpp"
#include <benchmark/benchmark.h>
#include <utility>

namespace {
using namespace compiler_bench;

enum class Stage { Compile, Preprocess, Parse, Generate };

void run_compiler(benchmark::State& state, Workload workload, Stage stage, bool reuse) {
    const auto source = load_source(workload, state.range(0));
    if (source.text.empty()) {
        state.SkipWithError(std::string("Missing or invalid fixture: ") + workload.file);
        return;
    }

    auto failure = [&](const LpcCompiler& compiler) {
        state.SkipWithError(compiler.messages().empty() ? "Unexpected compiler output" :
            compiler.messages().back().text);
    };

    // Validate once outside timing. Only the reused case retains this fabric.
    auto primed = std::make_shared<ManagedRuntime>();
    if (!prepare_dependencies(source, primed)) {
        state.SkipWithError("Cannot prepare dependencies");
        return;
    }
    CodeSize expected{};
    {
        LpcCompiler compiler;
        configure(compiler, primed);
        auto program = compiler.parse(source.text) ? compiler.generate_code() : nullptr;
        if (!program || has_diagnostics(compiler) || !program->bytecode_size() ||
                !valid_dependencies(source, *program)) {
            failure(compiler);
            return;
        }
        for (const auto& method : source.methods) {
            if (!program->lookup_method(method, nullptr)) {
                state.SkipWithError("Missing method: " + method);
                return;
            }
        }
        expected = measure(*program);
    }
    if (!reuse)
        primed.reset();

    for (auto _ : state) {
        state.PauseTiming();
        {
            auto fabric = reuse ? primed : std::make_shared<ManagedRuntime>();
            if (!reuse && !prepare_dependencies(source, fabric)) {
                state.SkipWithError("Cannot prepare dependencies");
                return;
            }
            std::shared_ptr<ObjectClass> program;
            std::string text;
            bool ok = true;
            if (stage == Stage::Compile)
                state.ResumeTiming();
            LpcCompiler compiler;
            configure(compiler, fabric);
            if (stage == Stage::Generate && !compiler.parse(source.text)) {
                failure(compiler);
                return;
            }
            if (stage != Stage::Compile)
                state.ResumeTiming();
            switch (stage) {
            case Stage::Compile:
                if (compiler.parse(source.text))
                    program = compiler.generate_code();
                break;
            case Stage::Preprocess:
                text = compiler.preprocess(source.text);
                break;
            case Stage::Parse:
                ok = compiler.parse(source.text);
                break;
            case Stage::Generate:
                program = compiler.generate_code();
                break;
            }
            state.PauseTiming();
            if (!ok || has_diagnostics(compiler) ||
                (stage == Stage::Preprocess && text.empty()) ||
                ((stage == Stage::Compile || stage == Stage::Generate) &&
                    (!program || measure(*program) != expected))) {
                failure(compiler);
                return;
            }
        }
        state.ResumeTiming();
    }

    state.counters["source_bytes"] = source.text.size();
    if (std::string_view(workload.file) == "includes.lpc")
        state.counters["header_bytes"] = std::filesystem::file_size(fixtures / "score.h");
    state.counters["functions"] = source.methods.size();
    if (stage != Stage::Generate)
        state.SetBytesProcessed(state.iterations() * source.text.size());
    if (stage == Stage::Compile || stage == Stage::Generate) {
        state.counters["bytecode_bytes"] = expected.bytes;
        if (source.mount != Mount::None) {
            state.counters["native_methods"] = source.referenced_methods;
            state.counters["native_imports"] = source.native_imports();
        }
        if (expected.parent_bytes) {
            state.counters["parent_bytecode_bytes"] = expected.parent_bytes;
            state.counters["combined_bytecode_bytes"] = expected.bytes + expected.parent_bytes;
        }
        state.counters["bytes_per_function"] = double(expected.bytes) / source.methods.size();
        state.counters["bytecode_per_source_byte"] = double(expected.bytes) / source.text.size();
        state.counters["numeric_slots"] = expected.slots;
        state.counters["numeric_bytes"] = expected.slots * sizeof(ConstPool::SlotType);
        state.counters["string_refs"] = expected.strings;
    }
}

const bool registered = [] {
    for (auto workload : workloads) {
        for (auto [stage, label] : {std::pair{Stage::Compile, "Compile"},
                {Stage::Preprocess, "Preprocess"}, {Stage::Parse, "Parse"},
                {Stage::Generate, "Generate"}}) {
            for (bool reuse : {false, true}) {
                auto name = std::string("BM_LpcCompiler/") + label + "/" +
                    workload.name + (reuse ? "/Reused" : "/Fresh");
                auto* bench = benchmark::RegisterBenchmark(name.c_str(), run_compiler,
                    workload, stage, reuse);
                bench->UseRealTime()->Unit(benchmark::kMicrosecond)->ArgName("copies");
                for (int copies : scales) {
                    bench->Arg(copies);
                    if (std::string_view(workload.name) == "Minimal")
                        break;
                }
            }
        }
    }
    return true;
}();

} // namespace
