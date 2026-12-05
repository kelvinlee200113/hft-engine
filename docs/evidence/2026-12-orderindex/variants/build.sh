#!/usr/bin/env bash
# Build the variant book benchmark next to include/, variants/, bench_variants.cpp.
# usage: build.sh <benchmark include dir> <libbenchmark.a> <libbenchmark_main.a>
set -euo pipefail
CXX=${CXX:-g++}; W="-std=c++20 -O3 -march=native -Wall -Wextra"
objs=()
for v in 1 2 3 4 5 6 7 8 9 10; do
  d=inc$v; rm -rf $d; cp -r include $d; cp variants/simd_index.hpp variants/take_index.hpp variants/robin_index.hpp $d/
  case $v in 4) cp variants/book_big.hpp $d/limit_order_book.hpp;; 5|8|10) cp variants/book_take.hpp $d/limit_order_book.hpp;; 7) cp variants/book_big_take.hpp $d/limit_order_book.hpp;; esac
  $CXX $W -I$d -I"$1" -DBOOK_VARIANT=$v -c bench_variants.cpp -o bv$v.o; objs+=(bv$v.o)
done
$CXX "${objs[@]}" "$3" "$2" -lpthread -o book_variants
$CXX $W -fsanitize=address,undefined -O1 -Iinc6 variants/check.cpp -o variant_check
