cmake_minimum_required(VERSION 3.20)
project(wait_on_address_test C)
# WaitOnAddress / WakeByAddress* on a Linux futex (src/platform/win32_compat.c),
# which the executor's hand-offs in xbox_memory_layout.c sleep on.
if(WIN32)
    message(FATAL_ERROR "This test covers the Linux futex path")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../../src/platform platform)
add_executable(wait_on_address_test test_main.c)
target_link_libraries(wait_on_address_test PRIVATE platform)
enable_testing()
add_test(NAME wait_on_address_test COMMAND wait_on_address_test)
