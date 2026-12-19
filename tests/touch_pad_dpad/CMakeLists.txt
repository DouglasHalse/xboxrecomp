cmake_minimum_required(VERSION 3.20)
project(touch_pad_dpad_regression C)
# The D-pad's per-finger state and the per-finger button union
# (src/video/touch_pad_dpad.h): the logic touch_pad.c's apply_buttons() and
# D-pad handlers run on Android. Header only, so it builds on every host.
set(CMAKE_C_STANDARD 11)
enable_testing()
add_executable(touch_pad_dpad_test test_main.c)
target_include_directories(touch_pad_dpad_test PRIVATE ../../src/video)
if(NOT MSVC)
    target_link_libraries(touch_pad_dpad_test PRIVATE m)
endif()
add_test(NAME touch_pad_dpad COMMAND touch_pad_dpad_test)
