// SPDX-License-Identifier: MIT

#include "lpc_compiler.hpp"
#include "object_class.hpp"
#include "vm_executor.hpp"
#include <benchmark/benchmark.h>

namespace {

void status_read(benchmark::State& state, bool use_method) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    const auto source = use_method ? R"(
        public status ready = 1;
        int get_ready() { return ready; }
        int run(object target, int n) {
            int sum = 0;
            for (int i = 0; i < n; i++) sum += target->get_ready();
            return sum;
        }
    )" : R"(
        public status ready = 1;
        int get_ready() { return ready; }
        int run(object target, int n) {
            int sum = 0;
            for (int i = 0; i < n; i++) sum += target->ready;
            return sum;
        }
    )";
    if (!compiler.parse(source)) {
        state.SkipWithError("Cannot parse status benchmark");
        return;
    }
    const auto program = compiler.generate_code();
    lpcvm::Execution entry(runtime);
    if (!program || !program->lookup_method("run", &entry)) {
        state.SkipWithError("Cannot compile status benchmark");
        return;
    }
    const auto target = LpcObject::create(runtime, "status-benchmark", program);
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    const int32_t count = static_cast<int32_t>(state.range(0));
    for (auto _ : state) {
        stack.push(target);
        stack.push(count);
        if (entry.execute(control, stack, 2) != 1 || stack.size() != 1 ||
            !control.empty() || !std::holds_alternative<int32_t>(stack.top()) ||
            std::get<int32_t>(stack.top()) != count) {
            state.SkipWithError("Invalid status benchmark result");
            return;
        }
        auto value = std::get<int32_t>(stack.top());
        benchmark::DoNotOptimize(value);
        stack.pop();
    }
    state.SetItemsProcessed(state.iterations() * count);
}

BENCHMARK_CAPTURE(status_read, Status, false)->Arg(4096);
BENCHMARK_CAPTURE(status_read, Method, true)->Arg(4096);

} // namespace
