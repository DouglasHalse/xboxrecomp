cmake_minimum_required(VERSION 3.20)
project(dxgi_vblank_model_test C)
# Pure arithmetic (src/video/dxgi_vblank_model.h): no runtime to link.
set(CMAKE_C_STANDARD 11)
add_executable(dxgi_vblank_model_test test_main.c)
target_include_directories(dxgi_vblank_model_test PRIVATE ../../src/video)
enable_testing()
add_test(NAME dxgi_vblank_model_test COMMAND dxgi_vblank_model_test)
