cmake_minimum_required(VERSION 3.20)
project(kernel_mods_test C)
set(CMAKE_C_STANDARD 11)
# kernel_mods.c is plain C with no runtime dependencies: build it alone.
add_executable(kernel_mods_test test_main.c ../../src/kernel/kernel_mods.c)
target_include_directories(kernel_mods_test PRIVATE ../../src/kernel)
enable_testing()
add_test(NAME kernel_mods_test COMMAND kernel_mods_test)
