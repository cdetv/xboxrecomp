cmake_minimum_required(VERSION 3.20)
project(xboxrecomp VERSION 0.9.0 LANGUAGES C)

# Xbox Static Recompilation Runtime Library
# Provides link-time libraries for statically recompiled Xbox games.
# Pattern: extract emulator subsystems (xemu) into reusable static libraries.
#
# Libraries:
#   xbox_kernel    - Xbox kernel replacement layer (147 imports → Win32)
#   xbox_d3d8      - D3D8 → D3D11 graphics compatibility
#   xbox_dsound    - DirectSound → software mixer compatibility
#   xbox_input     - Xbox gamepad → XInput compatibility
#   xbox_apu       - MCPX APU audio emulation (extracted from xemu)
#   xbox_nv2a      - NV2A GPU emulation (extracted from xemu)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Common definitions for all targets
add_compile_definitions(
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

# Option to build examples

# ── Runtime Libraries ─────────────────────────────────────────

# Platform: Win32/NT type vocabulary + POSIX implementation of generic
# Win32 host primitives. Carries no Xbox semantics; provides the foundation
# the kernel HLE and the graphics/audio/input layers build on.
# POSIX: SDL3 for audio and input (and later the window). A game project
# that builds the vendored SDL3 names its target (as on Windows for the
# PlayStation pads); a standalone build takes an installed SDL3.
if(NOT WIN32)
    # Imported targets aren't cached: on a re-configure the cached name is
    # there but the target is not, so look again then too.
    if(NOT XBOXRECOMP_SDL3_TARGET OR NOT TARGET ${XBOXRECOMP_SDL3_TARGET})
        find_package(SDL3 REQUIRED CONFIG)
        set(XBOXRECOMP_SDL3_TARGET SDL3::SDL3 CACHE STRING "" FORCE)
    endif()
endif()

# Linux: the GPU renderer (src/kernel/*_d3d11.c, nv2a_vsh_gpu.c,
# tex_replace.c) on DXVK-native (D3D11 and DXGI on Vulkan), its run-time
# HLSL compiler on vkd3d-shader. Off (the default): Linux has the software
# renderer only. The renderer's files test XBOX_D3D11, which the kernel
# library defines on Windows always and on Linux with this option. Both are
# found through CMAKE_PREFIX_PATH: DXVK-native's release (its usr/, headers
# in include/dxvk; its pkg-config files carry the prefix of the machine that
# built it, so they are not used) and vkd3d's install prefix.
if(NOT WIN32)
    option(XBOXRECOMP_DXVK
        "Linux: build the D3D11 renderer on DXVK-native + vkd3d-shader" OFF)
    if(XBOXRECOMP_DXVK)
        # windows_base.h: DXVK-native's own header, so a MinGW or Wine
        # d3d11.h elsewhere on the path is not taken for it.
        find_path(XBOXRECOMP_DXVK_INCLUDE_DIR windows_base.h
            PATH_SUFFIXES dxvk REQUIRED)
        find_library(XBOXRECOMP_DXVK_D3D11_LIB dxvk_d3d11 REQUIRED)
        find_library(XBOXRECOMP_DXVK_DXGI_LIB dxvk_dxgi REQUIRED)
        find_path(XBOXRECOMP_VKD3D_INCLUDE_DIR vkd3d_shader.h
            PATH_SUFFIXES vkd3d REQUIRED)
        find_library(XBOXRECOMP_VKD3D_SHADER_LIB vkd3d-shader REQUIRED)
        message(STATUS "xboxrecomp: D3D11 renderer on DXVK-native "
            "(${XBOXRECOMP_DXVK_INCLUDE_DIR}) + vkd3d-shader "
            "(${XBOXRECOMP_VKD3D_SHADER_LIB})")
        # SYSTEM: their headers' warnings are not ours.
        add_library(xbox_dxvk INTERFACE)
        target_include_directories(xbox_dxvk SYSTEM INTERFACE
            ${XBOXRECOMP_DXVK_INCLUDE_DIR})
        target_link_libraries(xbox_dxvk INTERFACE
            ${XBOXRECOMP_DXVK_D3D11_LIB} ${XBOXRECOMP_DXVK_DXGI_LIB})
        add_library(xbox_vkd3d_shader INTERFACE)
        target_include_directories(xbox_vkd3d_shader SYSTEM INTERFACE
            ${XBOXRECOMP_VKD3D_INCLUDE_DIR})
        target_link_libraries(xbox_vkd3d_shader INTERFACE
            ${XBOXRECOMP_VKD3D_SHADER_LIB})
    endif()
endif()

add_subdirectory(src/platform)

# Core: Xbox kernel replacement (memory layout, file I/O, threading, sync)
add_subdirectory(src/kernel)

# Graphics: D3D8 → D3D11 compatibility layer
add_subdirectory(src/d3d)

# Audio: DirectSound → software mixer compatibility
add_subdirectory(src/audio)

# Audio: MCPX APU hardware emulation (voice processor, DSP)
add_subdirectory(src/apu)

# GPU: NV2A hardware emulation (register handlers, MMIO, push buffer)
add_subdirectory(src/nv2a)

# USB: MCPX OHCI host controllers. A title's XAPI is statically linked and
# drives these registers directly, so a pad only exists if they do.
add_subdirectory(src/usb)

# Input: Xbox gamepad → XInput
add_subdirectory(src/input)

# Shared FMV player (Media Foundation -> D3D8 texture)
add_subdirectory(src/video)

# ── Umbrella target ───────────────────────────────────────────

# Convenience target that links all runtime libraries
add_library(xboxrecomp INTERFACE)
target_link_libraries(xboxrecomp INTERFACE
    xbox_kernel
    xbox_d3d8
    xbox_dsound
    xbox_input
    xbox_usb
    xbox_apu
    xbox_nv2a
    xbox_video
)

