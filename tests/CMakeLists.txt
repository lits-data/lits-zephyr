# SPDX-License-Identifier: Apache-2.0

# Host tests of the encoder against the test vectors of the Rust reference implementation
#
#   cmake -S tests -B build/tests && cmake --build build/tests && ctest --test-dir build/tests

cmake_minimum_required(VERSION 3.16)
project(lits_tests C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_executable(test_vectors test_vectors.c ../src/lits_encoder.c)
target_include_directories(test_vectors PRIVATE ../include)
target_compile_options(test_vectors PRIVATE -Wall -Wextra -Wconversion -Werror
                       -fsanitize=address,undefined -fno-sanitize-recover=all)
target_link_options(test_vectors PRIVATE -fsanitize=address,undefined)

enable_testing()
file(GLOB TEST_VECTORS ${CMAKE_CURRENT_SOURCE_DIR}/vectors/*.txt)
add_test(NAME test_vectors COMMAND test_vectors ${TEST_VECTORS})
