cmake_minimum_required(VERSION 3.20)
project(vbl_fifo_test C)
# Header-only (src/video/vbl_fifo.h): no runtime to link.
set(CMAKE_C_STANDARD 11)
add_executable(vbl_fifo_test test_main.c)
target_include_directories(vbl_fifo_test PRIVATE ../../src/video)
enable_testing()
add_test(NAME vbl_fifo_test COMMAND vbl_fifo_test)
