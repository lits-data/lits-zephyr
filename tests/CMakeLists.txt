# SPDX-License-Identifier: Apache-2.0

# Host tests of the encoder against the test vectors of the Rust reference implementation
#
#   cmake -S tests -B build/tests && cmake --build build/tests && ctest --test-dir build/tests

cmake_minimum_required(VERSION 3.16)
project(lits_tests C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

foreach(target test_vectors test_vectors_no_packing)
  add_executable(${target} test_vectors.c ../src/lits_encoder.c)
  target_include_directories(${target} PRIVATE ../include)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wconversion -Werror
                         -fsanitize=address,undefined -fno-sanitize-recover=all)
  target_link_options(${target} PRIVATE -fsanitize=address,undefined)
endforeach()
# same as CONFIG_LITS=y and CONFIG_LITS_PACKING=n in Zephyr
target_compile_definitions(test_vectors_no_packing PRIVATE CONFIG_LITS=1)

enable_testing()
file(GLOB TEST_VECTORS ${CMAKE_CURRENT_SOURCE_DIR}/vectors/*.txt)
add_test(NAME test_vectors COMMAND test_vectors ${TEST_VECTORS})

# vectors which don't contain packed groups have no separate file in no-packing
set(TEST_VECTORS_NO_PACKING)
foreach(file ${TEST_VECTORS})
  get_filename_component(name ${file} NAME)
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/vectors/no-packing/${name})
    set(file ${CMAKE_CURRENT_SOURCE_DIR}/vectors/no-packing/${name})
  endif()
  list(APPEND TEST_VECTORS_NO_PACKING ${file})
endforeach()
add_test(NAME test_vectors_no_packing COMMAND test_vectors_no_packing ${TEST_VECTORS_NO_PACKING})
