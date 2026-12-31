# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>

# Normalize build copies so binary fixture reads and compiler #includes see
# the same input regardless of the checkout's line endings.
file(GLOB compiler_fixtures RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" CONFIGURE_DEPENDS
    "fixtures/*.lpc" "fixtures/*.h")
foreach(fixture IN LISTS compiler_fixtures)
    configure_file("${fixture}" "${CMAKE_CURRENT_BINARY_DIR}/${fixture}" @ONLY NEWLINE_STYLE LF)
endforeach()

add_executable(run_bench
    bench_bytecode.hpp
    bench_bytecode.cpp
    bench_vm_stack.cpp
    bench_lpc_string.cpp
    bench_lpc_containers.cpp
    bench_macro_expansion.cpp
    bench_lpc_compiler.cpp
    bench_lpc_status.cpp
    bench_lpc_method.cpp
)
target_link_libraries(run_bench PRIVATE lpcvm_obj spdlog benchmark::benchmark_main)
target_compile_definitions(run_bench PRIVATE LPC_FIXTURE_DIR="${CMAKE_CURRENT_BINARY_DIR}/fixtures")

function(add_profile target source)
    add_executable(${target} ${source})
    target_link_libraries(${target} PRIVATE lpcvm_obj)
    target_compile_definitions(${target} PRIVATE LPC_FIXTURE_DIR="${CMAKE_CURRENT_BINARY_DIR}/fixtures")
    add_test(NAME ${target} COMMAND ${target})
endfunction()

add_profile(profile_fabric profile_compiler.cpp)

# Link the allocator runtime only into heap drivers. The VM and timing
# benchmarks keep their normal compile and link flags.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    include(CheckCXXSourceCompiles)
    include(CMakePushCheckState)
    cmake_push_check_state(RESET)
    set(CMAKE_REQUIRED_INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}")
    set(CMAKE_REQUIRED_DEFINITIONS -DLPC_HEAP_PROFILE)
    set(CMAKE_REQUIRED_LINK_OPTIONS -fsanitize=address)
    check_cxx_source_compiles([=[
        #include "compiler_heap.hpp"
        int main() { compiler_bench::verify_hooks(); }
    ]=] LPC_HAS_ALLOCATOR_HOOKS)
    cmake_pop_check_state()
    if(LPC_HAS_ALLOCATOR_HOOKS)
        add_profile(profile_heap profile_compiler.cpp)
        add_profile(profile_containers profile_containers.cpp)
        add_profile(profile_foreach profile_foreach.cpp)
        add_profile(profile_status profile_status.cpp)
        foreach(target profile_heap profile_containers profile_foreach profile_status)
            target_compile_definitions(${target} PRIVATE LPC_HEAP_PROFILE)
            target_link_options(${target} PRIVATE -fsanitize=address)
        endforeach()
    endif()
endif()
