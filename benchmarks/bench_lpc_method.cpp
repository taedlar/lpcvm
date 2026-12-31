// SPDX-License-Identifier: MIT

#include "lpc_compiler.hpp"
#include "object_class.hpp"
#include "vm_executor.hpp"
#include <benchmark/benchmark.h>

namespace {

std::shared_ptr<ObjectClass> make_target(benchmark::State& state,
                                         const std::shared_ptr<ManagedRuntime>& runtime) {
    LpcCompiler target_compiler;
    target_compiler.use_fabric(runtime);
    if (!target_compiler.parse("int value = 0; int get() { return !value; }")) {
        state.SkipWithError("Cannot parse remote method target");
        return {};
    }
    auto target_program = target_compiler.generate_code();
    if (!target_program) {
        state.SkipWithError("Cannot compile remote method target");
        return {};
    }
    for (int64_t i = 0; i < state.range(0); ++i) {
        auto child = std::make_shared<ObjectClass>(1);
        child->inherit_from(target_program);
        target_program = std::move(child);
    }
    return target_program;
}

void method_lookup(benchmark::State& state, bool cached) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto program = make_target(state, runtime);
    if (!program)
        return;
    lpcvm::Execution entry(runtime);
    for (auto _ : state) {
        const bool found = cached ? runtime->lookup_lpc_method(program, "get", entry)
                                  : program->lookup_method("get", &entry);
        if (!found || !entry.prog_ || entry.var0_ != static_cast<std::size_t>(state.range(0))) {
            state.SkipWithError("Invalid method lookup result");
            return;
        }
        benchmark::DoNotOptimize(entry.start_);
    }
}

void remote_method_call(benchmark::State& state) {
    auto runtime = std::make_shared<ManagedRuntime>();
    auto target_program = make_target(state, runtime);
    if (!target_program)
        return;
    const auto target = LpcObject::create(runtime, "method-benchmark", target_program);

    LpcCompiler caller_compiler;
    caller_compiler.use_fabric(runtime);
    if (!caller_compiler.parse(R"(
        int run(object target, int count) {
            int total = 0;
            for (int i = 0; i < count; ++i) total += target->get();
            return total;
        }
    )")) {
        state.SkipWithError("Cannot parse remote method caller");
        return;
    }
    auto caller = caller_compiler.generate_code();
    lpcvm::Execution entry(runtime);
    if (!caller || !caller->lookup_method("run", &entry)) {
        state.SkipWithError("Cannot compile remote method caller");
        return;
    }
    constexpr int32_t count = 1024;
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    for (auto _ : state) {
        stack.push(target);
        stack.push(count);
        if (entry.execute(control, stack, 2) != 1 || stack.size() != 1 ||
            !control.empty() || !std::holds_alternative<int32_t>(stack.top()) ||
            std::get<int32_t>(stack.top()) != count) {
            state.SkipWithError("Invalid remote method result");
            return;
        }
        auto value = std::get<int32_t>(stack.top());
        benchmark::DoNotOptimize(value);
        stack.pop();
    }
    state.SetItemsProcessed(state.iterations() * count);
}

BENCHMARK(remote_method_call)->Arg(0)->Arg(1)->Arg(4)->Arg(8);
BENCHMARK_CAPTURE(method_lookup, Direct, false)->Arg(0)->Arg(1)->Arg(4)->Arg(8);
BENCHMARK_CAPTURE(method_lookup, Cached, true)->Arg(0)->Arg(1)->Arg(4)->Arg(8);

} // namespace
