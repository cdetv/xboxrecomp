cmake_minimum_required(VERSION 3.20)
project(water_flow_regression C)
enable_testing()
# Better water's flow map and ripple pattern (src/kernel/water_flow.c): plain
# C, no graphics.
add_executable(water-flow-test water_flow_test.c ../../src/kernel/water_flow.c)
target_include_directories(water-flow-test PRIVATE ../../src/kernel)
if(NOT WIN32)
    target_link_libraries(water-flow-test PRIVATE m)
endif()
add_test(NAME water-flow COMMAND water-flow-test)
