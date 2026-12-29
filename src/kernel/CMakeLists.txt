cmake_minimum_required(VERSION 3.20)

# Xbox Kernel Replacement Layer
# Replaces 147 Xbox kernel imports with Win32 equivalents.
# Memory layout, file I/O, threading, synchronization, crypto, HAL.

set(KERNEL_SOURCES
    kernel_path.c
    host_info.c
    kernel_pool.c
    kernel_rtl.c
    kernel_memory.c
    kernel_file.c
    kernel_thread.c
    kernel_sync.c
    kernel_hal.c
    kernel_xbox.c
    kernel_ob.c
    kernel_io.c
    kernel_crypto.c
    kernel_thunks.c
    kernel_bridge.c
    xbox_memory_layout.c
    guest_vmem.c
    icall_feedback.c
    recomp_trace.c
    nv2a_pb_scan.c
    nv2a_pb_exec.c
    nv2a_draw_sw.c
    nv2a_draw_d3d11.c
    postfx_d3d11.c
    dof_d3d11.c
    mirror_d3d11.c
    ao_d3d11.c
    mblur_d3d11.c
    caustics_d3d11.c
    ring_d3d11.c
    sunshafts_d3d11.c
    ssr_d3d11.c
    vsync_d3d11.c
    hdr_d3d11.c
    tex_replace.c
    water_flow.c
    nv2a_vsh_interp.c
    nv2a_vsh_hlsl.c
    nv2a_vsh_gpu.c
    shader_pack.c
    nv2a_vsh_lit.c
    nv2a_vsh_scan.c
    nv2a_vsh_prescan.c
    nv2a_combiner.c
)

if(WIN32 OR XBOXRECOMP_DXVK)
    # The filter chain's anti-aliasing and FSR shaders (third_party/,
    # vendored) are compiled at run time like the rest of postfx_d3d11.c:
    # their source goes into the library as text.
    get_filename_component(XBOXRECOMP_ROOT_DIR
        "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
    foreach(pair "fxaa|fxaa/Fxaa3_11.h" "smaa|smaa/SMAA.hlsl"
                 "ffx_a|fsr1/ffx_a.h" "ffx_fsr1|fsr1/ffx_fsr1.h")
        string(REPLACE "|" ";" pair "${pair}")
        list(GET pair 0 name)
        list(GET pair 1 in)
        set(out "${CMAKE_CURRENT_BINARY_DIR}/postfx_text_${name}.c")
        add_custom_command(OUTPUT "${out}"
            COMMAND ${CMAKE_COMMAND}
                "-DIN=${XBOXRECOMP_ROOT_DIR}/third_party/${in}"
                "-DOUT=${out}" "-DNAME=postfx_text_${name}"
                -P "${XBOXRECOMP_ROOT_DIR}/cmake/embed_text.cmake"
            DEPENDS "${XBOXRECOMP_ROOT_DIR}/third_party/${in}"
                    "${XBOXRECOMP_ROOT_DIR}/cmake/embed_text.cmake"
            VERBATIM)
        list(APPEND KERNEL_SOURCES "${out}")
    endforeach()
endif()

add_library(xbox_kernel STATIC ${KERNEL_SOURCES})

# See src/platform/CMakeLists.txt: resolve src/ relative to this file, not via
# CMAKE_SOURCE_DIR, which is the consuming project's root under add_subdirectory().
get_filename_component(XBOXRECOMP_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

target_include_directories(xbox_kernel PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${XBOXRECOMP_SRC_DIR}
)

if(WIN32 OR XBOXRECOMP_DXVK)
    # SMAA's lookup images, as C headers (postfx_d3d11.c).
    target_include_directories(xbox_kernel PRIVATE
        "${XBOXRECOMP_ROOT_DIR}/third_party")
    # The GPU renderer (*_d3d11.c, nv2a_vsh_gpu.c, tex_replace.c and their
    # headers) is built where XBOX_D3D11 is defined:
    # always on Windows, on Linux with XBOXRECOMP_DXVK (DXVK-native,
    # top-level CMakeLists.txt). Without it those files are their stubs.
    target_compile_definitions(xbox_kernel PRIVATE XBOX_D3D11)
endif()

if(WIN32)
    # platform is an INTERFACE target on Windows: it contributes the src/
    # include path that "platform/xbox_winnt.h" resolves against.
    target_link_libraries(xbox_kernel PUBLIC platform kernel32 bcrypt
                          d3d11 dxgi dxguid d3dcompiler
                          windowscodecs ole32 uuid)
else()
    # Linux: platform layer (POSIX host primitives). No OpenSSL: kernel_crypto.c's
    # SHA-1 / RC4 / HMAC are its own software code on every host (a Linux game
    # build linked libcrypto.so.3 but took none of its symbols).
    target_link_libraries(xbox_kernel PUBLIC platform)
    if(XBOXRECOMP_DXVK)
        target_link_libraries(xbox_kernel PRIVATE xbox_dxvk xbox_vkd3d_shader)
        # Texture packs on Linux: tex_replace.c's twin, PNGs through SDL3.
        # D3DCompile / D3DCreateBlob on vkd3d-shader's C API.
        target_sources(xbox_kernel PRIVATE tex_replace_posix.c d3dcompile_vkd3d.c)
        target_link_libraries(xbox_kernel PRIVATE ${XBOXRECOMP_SDL3_TARGET})
    endif()
endif()

if(MSVC)
    target_compile_options(xbox_kernel PRIVATE /W4 /WX- /O2 /GS- /Gy)
    target_compile_definitions(xbox_kernel PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(xbox_kernel PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
endif()

target_compile_definitions(xbox_kernel PRIVATE $<$<CONFIG:Debug>:_DEBUG>)
