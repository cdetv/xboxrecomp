/**
 * The host's D3D11 headers for the GPU renderer: nv2a_draw_d3d11.c, its
 * effect files (postfx, dof, ao, mblur, vsync, hdr; *_d3d11.c / .h) and
 * nv2a_vsh_gpu.c. Each includes this (directly or through its own header)
 * where it included <windows.h> before, and tests XBOX_D3D11.
 *
 * XBOX_D3D11 says the renderer is built at all. The kernel library defines
 * it (src/kernel/CMakeLists.txt): on Windows always, on Linux with the
 * toolkit's XBOXRECOMP_DXVK option. Without it the renderer's files compile
 * to their stubs (Linux: the software renderer only) and this header brings
 * in nothing.
 *
 * The same header names on both systems: Windows' SDK, or on Linux
 * DXVK-native's (D3D11 and DXGI on Vulkan; its include/dxvk is on the
 * kernel library's path then), whose <windows.h> brings its own Win32 types
 * and whose d3d11.h / dxgi1_2.h carry the same C call macros
 * (ID3D11Device_CreateBuffer and so on, under COBJMACROS).
 * Linux's D3DCompile: DXVK's <d3dcompiler.h> only declares it; vkd3d's is
 * built for Windows' calling convention (ms_abi) on x86-64, so it is not
 * declared from vkd3d's own headers here (native Linux N3.9).
 */
#ifndef XBOXRECOMP_HOST_D3D11_H
#define XBOXRECOMP_HOST_D3D11_H

#if defined(_WIN32) && !defined(XBOX_D3D11)
#error "XBOX_D3D11 missing: the kernel library defines it on Windows (src/kernel/CMakeLists.txt)"
#endif

#if defined(XBOX_D3D11)

#ifndef COBJMACROS
#define COBJMACROS
#endif
#if !defined(_WIN32)
/* Linux: DXVK-native's <windows.h> first, then the toolkit's own Win32 layer
 * (xbox_winnt.h + win32_compat.h: critical sections, events, threads, files,
 * timers) on top of it, leaving DXVK the types both define
 * (XBOX_WINNT_DXVK, see xbox_winnt.h). */
#define XBOX_WINNT_DXVK 1
#include <windows.h>
#include "xbox_winnt.h"
#endif
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#if !defined(_WIN32)
/* d3dcompile_vkd3d.c: D3DCompile's compiler and version (vkd3d-shader), for
 * the shader caches' keys on Linux. */
const char *xbox_ShaderCompilerId(void);
#endif

#endif /* XBOX_D3D11 */

#endif /* XBOXRECOMP_HOST_D3D11_H */
