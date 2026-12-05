cmake_minimum_required(VERSION 3.20)
project(veh_posix_test C)
# Win32 vectored exception handling on Linux signals (src/platform/veh_posix.c):
# the register-trap hooks depend on it behaving like Windows VEH.
if(WIN32)
    message(FATAL_ERROR "This test covers the POSIX signal path")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../../src/platform platform)
add_executable(veh_posix_test test_main.c)
target_link_libraries(veh_posix_test PRIVATE platform)
enable_testing()
add_test(NAME veh_posix_test COMMAND veh_posix_test)
