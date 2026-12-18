# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>

if(WIN32)
    cmake_minimum_required(VERSION 4.0) # for FindFlex compatibility on Windows
else()
    cmake_minimum_required(VERSION 3.28)
endif()

project(lpcvm VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

include(CTest)
include(CMakeDependentOption)

cmake_dependent_option(BUILD_TESTING "Build unit tests" ON "NOT LPCVM_BUILD_TESTS" OFF)

# dependencies
include(FetchContent)

if(WIN32)
    find_program(BISON_EXECUTABLE NAMES bison win_bison REQUIRED)
    find_program(FLEX_EXECUTABLE NAMES flex win_flex REQUIRED)
endif()

find_package(BISON 3.2 REQUIRED)
find_package(FLEX 2.5 REQUIRED)

FetchContent_Declare(
    spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG v1.17.0
)
add_compile_definitions(SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_TRACE)
FetchContent_Declare(
    argparse
    GIT_REPOSITORY https://github.com/p-ranav/argparse.git
    GIT_TAG v3.2
)
FetchContent_Declare(
	GTest
	GIT_REPOSITORY https://github.com/google/googletest.git
	GIT_TAG v1.17.0
	EXCLUDE_FROM_ALL
)
FetchContent_Declare(
    benchmark
    GIT_REPOSITORY https://github.com/google/benchmark.git
    GIT_TAG v1.10.0
)
FetchContent_MakeAvailable(argparse spdlog)

# generate configuration header and add source directories
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/config.hpp.in
    ${CMAKE_BINARY_DIR}/config.hpp
)
include_directories(${CMAKE_BINARY_DIR})
add_subdirectory(src)

# unit tests
if(BUILD_TESTING)
    set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(GTest benchmark)
    add_subdirectory(tests)
    add_subdirectory(benchmarks)
endif()
