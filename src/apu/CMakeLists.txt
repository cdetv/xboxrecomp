# MCPX APU Emulation Library
# Extracted from xemu (https://github.com/xemu-project/xemu)
#
# Voice Processor (VP): ADPCM/PCM decode, sample mixing, envelopes, filters
# Global Processor (GP): Stub - effects bypass
# Encode Processor (EP): Stub - direct mixbin passthrough
#
# Three targets (apu_host.h explains the split):
#   xbox_apu_emu  the APU itself (LGPL, from xemu) + its audio output
#   xemu_apu      those objects as xemu_apu.dll (Windows) or libxemu_apu.so
#                 (POSIX), which the game's build copies next to its program
#                 (templates/new-game)
#   xbox_apu      what the program links: the host table, the library's
#                 loader and the register trap
# xbox_apu_emu_static: the APU objects as a static library, for tests that
# call into the APU directly.

add_library(xbox_apu_emu OBJECT
    apu_core.c
    apu_vp.c
    apu_dsp.c
    apu_fx.c
    apu_xaudio2.c
    apu_dll.c
)

if(NOT WIN32)
    # The sound output there: apu_xaudio2.h's functions on SDL3's audio
    # (apu_xaudio2.c is Windows-only).
    target_sources(xbox_apu_emu PRIVATE apu_out_sdl3.c)
endif()

target_include_directories(xbox_apu_emu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# qemu_shim.h lives in nv2a/ - shared QEMU type abstraction
target_include_directories(xbox_apu_emu PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../nv2a
)

# getenv and the log through the .exe (apu_dll_io.h); built for the DLL.
target_compile_definitions(xbox_apu_emu PRIVATE XEMU_APU_BUILD)
set_target_properties(xbox_apu_emu PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(MSVC)
    target_compile_options(xbox_apu_emu PRIVATE
        /W3
        /wd4244  # conversion warnings (float/double/int)
        /wd4146  # unary minus on unsigned
        /wd4267  # size_t to int conversion
        /FI${CMAKE_CURRENT_SOURCE_DIR}/apu_dll_io.h
    )
    target_compile_definitions(xbox_apu_emu PRIVATE
        _CRT_SECURE_NO_WARNINGS
        _USE_MATH_DEFINES
    )
else()
    target_compile_options(xbox_apu_emu PRIVATE
        -include ${CMAKE_CURRENT_SOURCE_DIR}/apu_dll_io.h)
endif()

if(WIN32)
    # xaudio2_8 for XAudio2Create, which apu_xaudio2.c calls directly.
    set(_apu_emu_libs platform kernel32 winmm xaudio2_8 ole32)
else()
    # POSIX: platform layer (Win32 primitives on POSIX) + SDL3 audio + libm
    set(_apu_emu_libs platform ${XBOXRECOMP_SDL3_TARGET} m)
endif()
target_link_libraries(xbox_apu_emu PRIVATE ${_apu_emu_libs})

add_library(xbox_apu_emu_static STATIC $<TARGET_OBJECTS:xbox_apu_emu>)
target_include_directories(xbox_apu_emu_static PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(xbox_apu_emu_static PUBLIC ${_apu_emu_libs})

add_library(xbox_apu STATIC
    apu_host.c
    apu_loader.c
    apu_mmio_hook.c
)
target_include_directories(xbox_apu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(xbox_apu PRIVATE platform)

if(WIN32)
    add_library(xemu_apu SHARED $<TARGET_OBJECTS:xbox_apu_emu>)
    target_link_libraries(xemu_apu PRIVATE ${_apu_emu_libs})
    # Loaded at run time, not linked: built whenever the runtime is.
    add_dependencies(xbox_apu xemu_apu)
else()
    # libxemu_apu.so, loaded with dlopen (apu_loader.c), so a player can swap
    # in one built from changed sources (LGPL), as xemu_apu.dll on Windows.
    # Only xemu_apu_connect is exported (xemu_apu.map). The Win32 layer is
    # not linked in: the library uses the program's (one handle table, one
    # SDL start lock), which the program exports, xemu_apu.dynlist below.
    add_library(xemu_apu SHARED $<TARGET_OBJECTS:xbox_apu_emu>)
    target_link_libraries(xemu_apu PRIVATE ${XBOXRECOMP_SDL3_TARGET} m)
    target_link_options(xemu_apu PRIVATE
        "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/xemu_apu.map")
    # Its libSDL3.so.0 is the one the program loaded already; a search path
    # of its own folder only (no build-tree path in a file that ships).
    set_target_properties(xemu_apu PROPERTIES
        LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/xemu_apu.map
        BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "$ORIGIN")
    add_dependencies(xbox_apu xemu_apu)
    # The program that links xbox_apu exports the Win32-layer functions the
    # library calls (a dlopen error names any one missing from the list).
    target_link_libraries(xbox_apu PUBLIC ${CMAKE_DL_LIBS})
    target_link_options(xbox_apu INTERFACE
        "LINKER:--dynamic-list=${CMAKE_CURRENT_SOURCE_DIR}/xemu_apu.dynlist")
endif()

if(MSVC)
    target_compile_options(xbox_apu PRIVATE /W3)
    target_compile_definitions(xbox_apu PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
