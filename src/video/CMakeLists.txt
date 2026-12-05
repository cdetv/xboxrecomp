# Shared FMV player: Media Foundation decode onto a D3D8 texture.
add_library(xbox_video STATIC
    video_player.c
    video_pump.c
    fb_present.c
)
target_include_directories(xbox_video PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)
target_link_libraries(xbox_video PUBLIC xbox_d3d8)
if(WIN32)
    target_link_libraries(xbox_video PUBLIC mfplat mfreadwrite mfuuid mf ole32)
else()
    # Native Linux: the framebuffer window is SDL3's (fb_present_sdl3.c);
    # fb_present.c keeps only what both share there.
    target_sources(xbox_video PRIVATE fb_present_sdl3.c)
    # xbox_input: the window feeds the keyboard-and-mouse pad (xbox_Kbm*); named
    # here so a static link puts it after this library (GNU ld reads them in
    # order: the toolkit tests that link the umbrella target failed without).
    target_link_libraries(xbox_video PRIVATE ${XBOXRECOMP_SDL3_TARGET} platform xbox_input)
    # With the GPU renderer (XBOXRECOMP_DXVK) the window can be its Vulkan
    # window: fb_present_sdl3.c tests XBOX_D3D11 as the renderer does.
    if(XBOXRECOMP_DXVK)
        target_compile_definitions(xbox_video PRIVATE XBOX_D3D11)
    endif()
endif()
