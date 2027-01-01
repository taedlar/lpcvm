// SPDX-License-Identifier: MIT

#include "compiler_heap.hpp"
#include "lpc_compiler.hpp"
#include "object_class.hpp"
#include "object_state.hpp"
#include "vm_executor.hpp"
#include <iostream>

extern "C" const char* __asan_default_options() { return "detect_leaks=0"; }

namespace {

void profile(std::size_t count) {
    auto runtime = std::make_shared<ManagedRuntime>();
    LpcCompiler compiler;
    compiler.use_fabric(runtime);
    std::string source;
    for (std::size_t i = 0; i < count; ++i)
        source += "status s" + std::to_string(i) + ";\n";
    if (!compiler.parse(source))
        throw std::runtime_error("Cannot parse status profile");
    const auto program = compiler.generate_code();
    if (!program)
        throw std::runtime_error("Cannot compile status profile");
    program->freeze();
    if (program->state_layout().num_statuses != count)
        throw std::runtime_error("Unexpected status profile layout");

    compiler_bench::Heap heap;
    compiler_bench::HeapWindow window(heap);
    auto object = lpcvm::create_shared<LpcObject>(runtime, program);
    const auto retained = heap;
    object.reset();
    window.stop();
    if (retained.live <= 0 || heap.live != 0)
        throw std::runtime_error("Invalid object allocation accounting");
    std::cout << count << ',' << sizeof(lpcvm::Object) << ',' << sizeof(LpcObject) << ','
              << sizeof(ObjectState) << ',' << retained.live << ',' << retained.count << '\n';
}

} // namespace

int main() {
    compiler_bench::verify_hooks();
    std::cout << "statuses,base_object_bytes,lpc_object_bytes,state_bytes,live_bytes,allocations\n";
    for (std::size_t count : {0, 1, 64, 120, 121, 130, 256})
        profile(count);
}
