cmake_minimum_required(VERSION 3.20)
project(hft_engine CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(ENABLE_TSAN "Build with ThreadSanitizer" OFF)

# TSAN must instrument both project code and dependencies.
if(ENABLE_TSAN)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fsanitize=thread -g -O1")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=thread")
else()
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O3 -march=native")
endif()

# Pinned test and benchmark dependencies.
include(FetchContent)

# Skip dependency tests/installers and dependency-owned warnings as errors.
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

# Strict warnings apply only to project targets.
set(PROJECT_WARNINGS -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror)

add_executable(hft_main      src/main.cpp)
add_executable(hft_test      src/test.cpp)
add_executable(hft_alloc_test src/alloc_test.cpp)
add_executable(hft_bench     src/bench.cpp)
add_executable(hft_bench_index src/bench_order_index.cpp)
add_executable(hft_bench_meta src/bench_meta.cpp)
add_executable(hft_bench_tech src/bench_techniques.cpp)
add_executable(hft_bench_latency src/bench_latency.cpp)
add_executable(hft_fuzz      src/fuzz.cpp)

foreach(tgt hft_main hft_test hft_alloc_test hft_bench hft_bench_index hft_bench_meta hft_bench_tech hft_bench_latency hft_fuzz)
    target_compile_options(${tgt}     PRIVATE ${PROJECT_WARNINGS})
    target_include_directories(${tgt} PRIVATE ${CMAKE_SOURCE_DIR}/include)
endforeach()

# One binary, three books: bench_book.cpp compiled once per id-lookup variant.
add_executable(hft_bench_book)
foreach(variant 1 2 3)
    add_library(bench_book_${variant} OBJECT src/bench_book.cpp)
    target_compile_definitions(bench_book_${variant} PRIVATE BOOK_VARIANT=${variant})
    target_compile_options(bench_book_${variant} PRIVATE ${PROJECT_WARNINGS})
    target_include_directories(bench_book_${variant} PRIVATE ${CMAKE_SOURCE_DIR}/include)
    target_link_libraries(bench_book_${variant} PRIVATE benchmark::benchmark)
    target_sources(hft_bench_book PRIVATE $<TARGET_OBJECTS:bench_book_${variant}>)
endforeach()
target_link_libraries(hft_bench_book benchmark::benchmark_main pthread)

target_link_libraries(hft_test  GTest::gtest_main pthread)
target_link_libraries(hft_alloc_test GTest::gtest_main pthread)
target_link_libraries(hft_bench benchmark::benchmark pthread)
target_link_libraries(hft_bench_index benchmark::benchmark pthread)
target_link_libraries(hft_main  pthread)
target_link_libraries(hft_bench_tech pthread)
target_link_libraries(hft_bench_latency pthread)
target_link_libraries(hft_fuzz  pthread)
