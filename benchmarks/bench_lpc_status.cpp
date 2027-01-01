// SPDX-License-Identifier: MIT

#include "lpc_compiler.hpp"
#include "object_class.hpp"
#include "object_state.hpp"
#include "vm_executor.hpp"
#include <benchmark/benchmark.h>

namespace {

void status_construct(benchmark::State& state) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    std::string source;
    for (int64_t i = 0; i < state.range(0); ++i)
        source += "status s" + std::to_string(i) + ";\n";
    if (!compiler.parse(source)) {
        state.SkipWithError("Cannot parse status construction benchmark");
        return;
    }
    const auto program = compiler.generate_code();
    if (!program) {
        state.SkipWithError("Cannot compile status construction benchmark");
        return;
    }
    program->freeze();
    if (program->state_layout().num_statuses != static_cast<std::size_t>(state.range(0))) {
        state.SkipWithError("Unexpected status construction layout");
        return;
    }
    for (auto _ : state) {
        auto object = lpcvm::create_shared<LpcObject>(runtime, program);
        benchmark::DoNotOptimize(object);
        benchmark::ClobberMemory();
    }
    state.counters["object_bytes"] = sizeof(LpcObject);
    state.counters["state_bytes"] = sizeof(ObjectState);
}

void status_write(benchmark::State& state) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    if (!compiler.parse("status ready; int toggle() { return ready = !ready; }")) {
        state.SkipWithError("Cannot parse status write benchmark");
        return;
    }
    const auto program = compiler.generate_code();
    if (!program) {
        state.SkipWithError("Cannot compile status write benchmark");
        return;
    }
    auto object = lpcvm::create_shared<LpcObject>(runtime, program);
    const auto method = runtime->make_shared_string("toggle");
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    int32_t expected = 0;
    for (auto _ : state) {
        expected = 1 - expected;
        if (object->call_method(&*method, &stack, &control, 0) != 1 ||
            stack.size() != 1 || !control.empty() ||
            !std::holds_alternative<int32_t>(stack.top()) ||
            std::get<int32_t>(stack.top()) != expected) {
            state.SkipWithError("Invalid status write benchmark result");
            return;
        }
        auto value = std::get<int32_t>(stack.top());
        benchmark::DoNotOptimize(value);
        stack.pop();
    }
}

void status_read(benchmark::State& state, bool use_method, bool local) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    const auto source = local ? (use_method ? R"(
        public status ready = 1;
        int get_ready() { return ready; }
        int run(int n) {
            int sum = 0;
            for (int i = 0; i < n; i++) sum += get_ready();
            return sum;
        }
    )" : R"(
        public status ready = 1;
        int get_ready() { return ready; }
        int run(int n) {
            int sum = 0;
            for (int i = 0; i < n; i++) sum += ready;
            return sum;
        }
    )") : (use_method ? R"(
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
    )");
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
    if (local) {
        auto object = target.lock();
        auto* lpc_object = object ? dynamic_cast<LpcObject*>(&**object) : nullptr;
        if (!lpc_object || !lpc_object->program()) {
            state.SkipWithError("Cannot create local status benchmark object");
            return;
        }
        entry.with_object(object->dynamic_pointer_cast<LpcObject>());
    }
    lpcvm::DataStack stack;
    lpcvm::ReturnStack control;
    const int32_t count = static_cast<int32_t>(state.range(0));
    for (auto _ : state) {
        if (!local)
            stack.push(target);
        stack.push(count);
        if (entry.execute(control, stack, local ? 1 : 2) != 1 || stack.size() != 1 ||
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

BENCHMARK(status_construct)->Arg(0)->Arg(1)->Arg(64)->Arg(120)->Arg(121)->Arg(130)->Arg(256);
BENCHMARK(status_write);
BENCHMARK_CAPTURE(status_read, Status, false, false)->Arg(4096);
BENCHMARK_CAPTURE(status_read, Method, true, false)->Arg(4096);
BENCHMARK_CAPTURE(status_read, LocalStatus, false, true)->Arg(4096);
BENCHMARK_CAPTURE(status_read, LocalMethod, true, true)->Arg(4096);

} // namespace
