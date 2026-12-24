// SPDX-License-Identifier: MIT

#include "container_fixtures.hpp"
#include "compiler_heap.hpp"
#include <iostream>

// Exit-time leak scans are independent of the allocation counters.
extern "C" const char* __asan_default_options() { return "detect_leaks=0"; }

namespace {
using namespace container_bench;

template<class Ref, bool presize>
void profile(const char* name, int32_t n) {
    ManagedRuntime runtime;
    compiler_bench::Heap heap;
    compiler_bench::HeapWindow window(heap);
    auto ref = build<Ref, presize>(runtime, n);
    const auto populated = heap;
    const bool correct = valid(*ref, n);
    ref.reset();
    window.stop();
    if (!correct || heap.live != 0 || populated.live <= 0 ||
        populated.peak < populated.live || populated.allocated < populated.peak)
        throw std::runtime_error("Invalid container contents or heap accounting");
    std::cout << name << ',' << n << ',' << populated.live << ',' << static_cast<double>(populated.live) / n
              << ',' << populated.peak << ',' << populated.allocated << ',' << populated.count << '\n';
}
} // namespace

int main() {
    compiler_bench::verify_hooks();
    std::cout << "case,entries,live_bytes,live_bytes_per_entry,peak_bytes,allocated_bytes,allocations\n";
    for (auto n : container_bench::sizes) {
        profile<LpcArrayRef, true>("Array", n);
        profile<LpcMappingRef, false>("Mapping", n);
        profile<LpcMappingRef, true>("MappingReserved", n);
    }
}
