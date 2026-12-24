// SPDX-License-Identifier: MIT

#include "foreach_fixture.hpp"
#include <benchmark/benchmark.h>

namespace {
using namespace container_bench;

template<class Ref, bool presize>
void lifecycle(benchmark::State& state) {
    ManagedRuntime runtime;
    const auto n = static_cast<int32_t>(state.range(0));
    if (!valid(*build<Ref, presize>(runtime, n), n)) {
        state.SkipWithError("Invalid populated container");
        return;
    }
    for (auto _ : state) {
        auto ref = build<Ref, presize>(runtime, n);
        benchmark::DoNotOptimize(*ref);
        benchmark::ClobberMemory();
    }
    state.SetItemsProcessed(state.iterations() * n);
}

enum class Access { Read, Update, Miss };

template<class Ref, Access op>
void access_entries(benchmark::State& state) {
    ManagedRuntime runtime;
    const auto n = static_cast<int32_t>(state.range(0));
    auto ref = build<Ref, true>(runtime, n);
    int64_t sum = 0;
    for (auto _ : state) {
        sum = 0;
        for (int32_t i = 0; i < n; ++i) {
            if constexpr (op == Access::Update) {
                slot(*ref, i).value = i + 1;
            } else if constexpr (op == Access::Miss) {
                sum += lookup(*ref, n + i) != nullptr;
            } else {
                auto* entry = lookup(*ref, i);
                if (!entry) {
                    state.SkipWithError("Missing container entry");
                    return;
                }
                sum += std::get<int32_t>(entry->value);
            }
        }
        benchmark::DoNotOptimize(sum);
        benchmark::ClobberMemory();
    }
    const int64_t expected = op == Access::Read ? int64_t{n} * (n - 1) / 2 : 0;
    if (sum != expected || !valid(*ref, n, op == Access::Update ? 1 : 0))
        state.SkipWithError("Incorrect container access result");
    state.SetItemsProcessed(state.iterations() * n);
}

template<class Ref, bool pairs>
void foreach_entries(benchmark::State& state) {
    const auto n = static_cast<int32_t>(state.range(0));
    Foreach<Ref, pairs> loop(n);
    for (auto _ : state)
        loop.run();
    state.SetItemsProcessed(state.iterations() * n);
}

void container_sizes(benchmark::Benchmark* bench) {
    for (auto n : sizes)
        bench->Arg(n);
    bench->ArgName("entries");
}

BENCHMARK_TEMPLATE(lifecycle, LpcArrayRef, true)->Name("BM_LpcArray/Build")->Apply(container_sizes);
BENCHMARK_TEMPLATE(lifecycle, LpcMappingRef, false)->Name("BM_LpcMapping/Build")->Apply(container_sizes);
BENCHMARK_TEMPLATE(lifecycle, LpcMappingRef, true)->Name("BM_LpcMapping/BuildReserved")->Apply(container_sizes);
BENCHMARK_TEMPLATE(access_entries, LpcArrayRef, Access::Read)->Name("BM_LpcArray/Read")->Apply(container_sizes);
BENCHMARK_TEMPLATE(access_entries, LpcArrayRef, Access::Update)->Name("BM_LpcArray/Update")->Apply(container_sizes);
BENCHMARK_TEMPLATE(access_entries, LpcMappingRef, Access::Read)->Name("BM_LpcMapping/Read")->Apply(container_sizes);
BENCHMARK_TEMPLATE(access_entries, LpcMappingRef, Access::Update)->Name("BM_LpcMapping/Update")->Apply(container_sizes);
BENCHMARK_TEMPLATE(access_entries, LpcMappingRef, Access::Miss)->Name("BM_LpcMapping/Miss")->Apply(container_sizes);

BENCHMARK_TEMPLATE(foreach_entries, LpcArrayRef, false)->Name("BM_LpcArray/ForeachValue")->Apply(container_sizes);
BENCHMARK_TEMPLATE(foreach_entries, LpcArrayRef, true)->Name("BM_LpcArray/ForeachIndexValue")->Apply(container_sizes);
BENCHMARK_TEMPLATE(foreach_entries, LpcMappingRef, false)->Name("BM_LpcMapping/ForeachValue")->Apply(container_sizes);
BENCHMARK_TEMPLATE(foreach_entries, LpcMappingRef, true)->Name("BM_LpcMapping/ForeachKeyValue")->Apply(container_sizes);

} // namespace
