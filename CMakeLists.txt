cmake_minimum_required(VERSION 3.20)
project(hft_engine CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(ENABLE_TSAN "Build with ThreadSanitizer" OFF)

# ---------------------------------------------------------------------------
# GLOBAL flags — apply to EVERYTHING, our code and FetchContent dependencies.
# TSAN must instrument the whole program; a race detector blind to part of
# the binary produces false reports and misses real races.
# ---------------------------------------------------------------------------
if(ENABLE_TSAN)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fsanitize=thread -g -O1")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=thread")
else()
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O3 -march=native")
endif()

# ---------------------------------------------------------------------------
# Dependencies — FetchContent (pinned). A fresh clone builds with no system
# packages: CMake downloads these exact versions into build/ and compiles them.
# Chosen over find_package so a stranger can clone + build with zero apt deps.
# ---------------------------------------------------------------------------
include(FetchContent)

# Don't build the dependencies' own tests/installers, and don't let Google
# Benchmark's internal -Werror fail our build on a newer compiler (g++ 15).
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_WERROR  OFF CACHE BOOL "" FORCE)
set(INSTALL_GTEST            OFF CACHE BOOL "" FORCE)

FetchContent_Declare(googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.14.0)
FetchContent_Declare(benchmark
    GIT_REPOSITORY https://github.com/google/benchmark.git
    GIT_TAG        v1.8.3)
FetchContent_MakeAvailable(googletest benchmark)

# ---------------------------------------------------------------------------
# PRIVATE strict warnings — apply ONLY to our targets, never to the deps.
# -Werror + -Wconversion/-Wshadow on third-party headers would fail the build
# on style nits in code we don't own and can't fix.
# ---------------------------------------------------------------------------
set(PROJECT_WARNINGS -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror)

add_executable(hft_main      src/main.cpp)
add_executable(hft_test      src/test.cpp)
add_executable(hft_bench     src/bench.cpp)
add_executable(hft_bench_meta src/bench_meta.cpp)
add_executable(hft_bench_tech src/bench_techniques.cpp)
add_executable(hft_bench_latency src/bench_latency.cpp)
add_executable(hft_fuzz      src/fuzz.cpp)

# Per-target, PRIVATE: warnings + our include/ path do not leak into deps.
foreach(tgt hft_main hft_test hft_bench hft_bench_meta hft_bench_tech hft_bench_latency hft_fuzz)
    target_compile_options(${tgt}     PRIVATE ${PROJECT_WARNINGS})
    target_include_directories(${tgt} PRIVATE ${CMAKE_SOURCE_DIR}/include)
endforeach()

target_link_libraries(hft_test  GTest::gtest_main pthread)
target_link_libraries(hft_bench benchmark::benchmark pthread)
target_link_libraries(hft_main  pthread)
target_link_libraries(hft_bench_tech pthread)
target_link_libraries(hft_bench_latency pthread)
target_link_libraries(hft_fuzz  pthread)
