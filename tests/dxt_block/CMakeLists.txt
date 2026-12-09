cmake_minimum_required(VERSION 3.20)
project(dxt_block_test C)
# Header-only (src/d3d/d3d8_swizzle.h): no runtime to link.
set(CMAKE_C_STANDARD 11)
add_executable(dxt_block_test test_main.c)
target_include_directories(dxt_block_test PRIVATE ../../src/d3d)
enable_testing()
add_test(NAME dxt_block_test COMMAND dxt_block_test)
