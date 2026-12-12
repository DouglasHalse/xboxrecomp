cmake_minimum_required(VERSION 3.20)
project(apu_trap_silence_test C)
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(apu_trap_silence_test test_main.c)
target_include_directories(apu_trap_silence_test PRIVATE ../../src ../../src/apu)
target_link_libraries(apu_trap_silence_test PRIVATE xboxrecomp)
enable_testing()
# Two arms, one process each: the switch is read once, so a single process can
# only ever exercise one of them -- and the off arm is the negative control.
add_test(NAME apu_trap_silence_on COMMAND apu_trap_silence_test)
set_tests_properties(apu_trap_silence_on PROPERTIES
                     ENVIRONMENT "RECOMP_APU_TRAP_SILENCE=1")
add_test(NAME apu_trap_silence_off COMMAND apu_trap_silence_test)
set_tests_properties(apu_trap_silence_off PROPERTIES
                     ENVIRONMENT "RECOMP_APU_TRAP_SILENCE=0")
