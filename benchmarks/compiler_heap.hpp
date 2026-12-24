// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <stdexcept>

namespace compiler_bench {

struct Heap {
    std::int64_t live = 0;
    std::int64_t peak = 0;
    std::int64_t allocated = 0;
    std::int64_t count = 0;
};

// The profiler runs on one thread. A negative delta is possible when sweeping
// allocations made before the measurement window.
inline thread_local Heap* active_heap = nullptr;

struct HeapWindow {
    explicit HeapWindow(Heap& heap) { active_heap = &heap; }
    void stop() { active_heap = nullptr; }
    ~HeapWindow() { stop(); }
};

#ifdef LPC_HEAP_PROFILE
// GCC ships the sanitizer runtime but may omit allocator_interface.h.
extern "C" int __sanitizer_install_malloc_and_free_hooks(
    void (*)(const volatile void*, std::size_t), void (*)(const volatile void*));
extern "C" std::size_t __sanitizer_get_allocated_size(const volatile void*);

inline void record_allocation(const volatile void*, std::size_t bytes) {
    if (auto* heap = active_heap) {
        heap->live += static_cast<std::int64_t>(bytes);
        heap->peak = std::max(heap->peak, heap->live);
        heap->allocated += bytes;
        ++heap->count;
    }
}

inline void record_release(const volatile void* ptr) {
    if (active_heap && ptr)
        active_heap->live -= static_cast<std::int64_t>(__sanitizer_get_allocated_size(ptr));
}

inline void verify_hooks() {
    if (!__sanitizer_install_malloc_and_free_hooks(record_allocation, record_release))
        throw std::runtime_error("Cannot install allocation hooks");

    // Force actual allocation calls even under Release optimization.
    auto* volatile allocate = &std::malloc;
    auto* volatile resize = &std::realloc;
    auto* volatile release = &std::free;
    Heap test;
    HeapWindow window(test);
    void* p = allocate(37);
    p = resize(p, 73);
    void* q = ::operator new(41);
    const bool ok = test.live == 114 && test.peak == 114 &&
        test.allocated == 151 && test.count == 3;
    release(p);
    ::operator delete(q);
    window.stop();
    if (!ok || test.live != 0)
        throw std::runtime_error("Allocation hook self-test failed");
}
#endif

} // namespace compiler_bench
