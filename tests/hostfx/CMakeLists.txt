cmake_minimum_required(VERSION 3.20)
project(hostfx_regression C)
enable_testing()
# Windows only (D3D11; WARP, so no GPU is needed): the zone ring, the sun
# shafts and the water reflections (src/kernel/ring_d3d11.c,
# sunshafts_d3d11.c, ssr_d3d11.c) over a scene traced on the CPU.
add_executable(hostfx-test hostfx_test.c ../../src/kernel/ring_d3d11.c
               ../../src/kernel/sunshafts_d3d11.c ../../src/kernel/ssr_d3d11.c)
target_include_directories(hostfx-test PRIVATE ../../src/kernel)
# The renderer's files are built where XBOX_D3D11 is defined (Windows: always).
target_compile_definitions(hostfx-test PRIVATE XBOX_D3D11 _CRT_SECURE_NO_WARNINGS)
target_link_libraries(hostfx-test PRIVATE d3d11 dxguid d3dcompiler)
add_test(NAME hostfx COMMAND hostfx-test)
