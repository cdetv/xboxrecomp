cmake_minimum_required(VERSION 3.20)
project(apu_denormals_test C)
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(apu_denormals_test test_main.c)
target_include_directories(apu_denormals_test PRIVATE ../../src ../../src/apu)
# xbox_apu_emu_static first: the APU internals linked in (the .exe gets them
# from xemu_apu.dll, which exports only xemu_apu_connect).
target_link_libraries(apu_denormals_test PRIVATE xbox_apu_emu_static xboxrecomp)
enable_testing()
add_test(NAME apu_denormals COMMAND apu_denormals_test)
