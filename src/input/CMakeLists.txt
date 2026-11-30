# Xbox Input → XInput Compatibility Layer

add_library(xbox_input STATIC
    xinput_device.c
    kbm_pad.c
)

target_include_directories(xbox_input PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

if(WIN32)
    target_link_libraries(xbox_input PUBLIC platform xinput)
    target_sources(xbox_input PRIVATE sdl_pads.c)
    # The gyro's calibration and gravity: GamepadMotionHelpers (MIT, one
    # C++ header, third_party/gamepadmotionhelpers), behind a C front.
    enable_language(CXX)
    target_sources(xbox_input PRIVATE gyro_motion.cpp)
    target_include_directories(xbox_input PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/gamepadmotionhelpers)
    # PlayStation pads (sdl_pads.c): the game project builds SDL3 and names
    # its target here, e.g. SDL3::SDL3-static. Without one, XInput only.
    set(XBOXRECOMP_SDL3_TARGET "" CACHE STRING
        "SDL3 target for PlayStation controllers (empty: XInput only)")
    if(XBOXRECOMP_SDL3_TARGET)
        if(NOT TARGET ${XBOXRECOMP_SDL3_TARGET})
            message(FATAL_ERROR "XBOXRECOMP_SDL3_TARGET: no target "
                                "${XBOXRECOMP_SDL3_TARGET}")
        endif()
        target_link_libraries(xbox_input PRIVATE ${XBOXRECOMP_SDL3_TARGET})
        target_compile_definitions(xbox_input PRIVATE XBOX_INPUT_SDL3=1)
    endif()
else()
    # Every pad through SDL3 (sdl_pads.c, host pads 0-7). Its SDL half comes
    # with native Linux piece N3.7 step 3; until then its stubs: no pads,
    # the keyboard and mouse and scripted presses only.
    target_link_libraries(xbox_input PUBLIC platform ${XBOXRECOMP_SDL3_TARGET})
    target_sources(xbox_input PRIVATE sdl_pads.c)
endif()

if(MSVC)
    target_compile_options(xbox_input PRIVATE /W4 /O2)
else()
    target_compile_options(xbox_input PRIVATE -Wall -Wextra -O2)
endif()
