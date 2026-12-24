// SPDX-License-Identifier: MIT

#include "foreach_fixture.hpp"
#include "compiler_heap.hpp"
#include <iostream>

extern "C" const char* __asan_default_options() { return "detect_leaks=0"; }

namespace {
template<class Ref, bool pairs>
void profile(const char* name, int32_t n) {
    container_bench::Foreach<Ref, pairs> loop(n);
    compiler_bench::Heap heap;
    compiler_bench::HeapWindow window(heap);
    loop.run();
    window.stop();
    if (heap.live != 0)
        throw std::runtime_error("Foreach retained heap after warmup");
    std::cout << name << ',' << n << ',' << heap.peak << ',' << heap.allocated
              << ',' << heap.count << '\n';
}
} // namespace

int main() {
    compiler_bench::verify_hooks();
    std::cout << "case,entries,peak_bytes,allocated_bytes,allocations\n";
    for (auto n : container_bench::sizes) {
        profile<LpcArrayRef, false>("Array/ForeachValue", n);
        profile<LpcArrayRef, true>("Array/ForeachIndexValue", n);
        profile<LpcMappingRef, false>("Mapping/ForeachValue", n);
        profile<LpcMappingRef, true>("Mapping/ForeachKeyValue", n);
    }
}
