cmake_minimum_required(VERSION 3.20)
project(mmio_decode_test C)
# The trapped-MMIO instruction decoder (src/platform/mmio_decode.h) as a pure
# function: encoded instructions in, a CONTEXT and device calls out. Windows
# and Linux x86-64 (the POSIX CONTEXT is xbox_winnt.h's).
set(CMAKE_C_STANDARD 11)
add_executable(mmio_decode_test test_main.c)
target_include_directories(mmio_decode_test PRIVATE ../../src/platform ../../src)
enable_testing()
add_test(NAME mmio_decode_test COMMAND mmio_decode_test)
