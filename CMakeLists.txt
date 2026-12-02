cmake_minimum_required(VERSION 3.16)
project(bplustree CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
add_compile_options(-Wall -Wextra -Wpedantic -Werror)

option(BPT_SANITIZE "Build with AddressSanitizer and UBSan" OFF)
set(BPT_TEST_ARGS "" CACHE STRING "extra arguments for the unit tests, e.g. --quick")
if(BPT_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

add_library(bpt src/pager.cpp src/btree.cpp)
target_include_directories(bpt PUBLIC include)

add_executable(bptctl src/bptctl.cpp)
target_link_libraries(bptctl bpt)

add_executable(bpt_tests tests/test_btree.cpp)
target_link_libraries(bpt_tests bpt)

enable_testing()
add_test(NAME unit COMMAND bpt_tests ${BPT_TEST_ARGS})

# The benchmark compares against SQLite when its development files are installed.
find_package(SQLite3 QUIET)
add_executable(bpt_bench bench/bench.cpp)
target_link_libraries(bpt_bench bpt)
if(SQLite3_FOUND)
  target_compile_definitions(bpt_bench PRIVATE BPT_HAVE_SQLITE=1)
  target_link_libraries(bpt_bench SQLite::SQLite3)
endif()
add_test(NAME cli COMMAND sh ${CMAKE_SOURCE_DIR}/tests/cli_test.sh $<TARGET_FILE:bptctl>)
