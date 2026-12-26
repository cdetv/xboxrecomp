cmake_minimum_required(VERSION 3.20)
project(shader_pack_regression C)
enable_testing()
# The packed shader cache (src/kernel/shader_pack.c): files only, no graphics.
add_executable(shader-pack-test shader_pack_test.c ../../src/kernel/shader_pack.c)
target_include_directories(shader-pack-test PRIVATE ../../src/kernel)
target_compile_definitions(shader-pack-test PRIVATE XBOX_D3D11 _CRT_SECURE_NO_WARNINGS)
add_test(NAME shader-pack COMMAND shader-pack-test)
