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
    # Every pad through SDL3 (sdl_pads.c, host pads 0-7), gyro included
    # (gyro_motion.cpp; GamepadMotionHelpers needs C++17, std::clamp). Its
    # header is a system include here: clang warns about its comments and an
    # unused parameter, which are left as vendored.
    enable_language(CXX)
    target_link_libraries(xbox_input PUBLIC platform ${XBOXRECOMP_SDL3_TARGET})
    # gyro_motion.cpp needs the C++ runtime: a program linked as C (the
    # toolkit's C test projects) gets it here; one linked as C++ has it.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_libraries(xbox_input INTERFACE $<$<LINK_LANGUAGE:C>:stdc++>)
    endif()
    target_sources(xbox_input PRIVATE sdl_pads.c gyro_motion.cpp)
    target_include_directories(xbox_input SYSTEM PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/gamepadmotionhelpers)
    target_compile_features(xbox_input PRIVATE cxx_std_17)
    target_compile_definitions(xbox_input PRIVATE XBOX_INPUT_SDL3=1)
endif()

if(MSVC)
    target_compile_options(xbox_input PRIVATE /W4 /O2)
else()
    target_compile_options(xbox_input PRIVATE -Wall -Wextra -O2)
endif()
