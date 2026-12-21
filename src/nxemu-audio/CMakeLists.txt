cmake_minimum_required(VERSION 3.18)
project(nxemu-audio LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT TARGET cubeb)
    set(USE_SANITIZERS OFF CACHE BOOL "cubeb: skip sanitizers-cmake" FORCE)
    if(APPLE OR WIN32 OR ANDROID)
        set(BUNDLE_SPEEX ON CACHE BOOL "cubeb: use bundled Speex resampler" FORCE)
    endif()
    set(BUILD_TESTS OFF CACHE BOOL "cubeb: skip gtest" FORCE)
    set(BUILD_TOOLS OFF CACHE BOOL "cubeb: skip tools" FORCE)
    add_subdirectory("${CMAKE_SOURCE_DIR}/external/cubeb" "${CMAKE_BINARY_DIR}/external/cubeb")
endif()

set(NXEMU_AUDIO_SOURCES
    nxemu-audio.cpp
    audio_opus.cpp
    audio_opus.h
    audio_settings.cpp
    audio_settings.h
    audio_settings_identifiers.h
    audio_system.cpp
    audio_system.h
)

set(YUZU_AUDIO_CORE_DIR "${CMAKE_SOURCE_DIR}/src/yuzu_audio_core")
file(GLOB_RECURSE YUZU_AUDIO_DSP_SOURCES CONFIGURE_DEPENDS
    "${YUZU_AUDIO_CORE_DIR}/adsp/*.cpp"
    "${YUZU_AUDIO_CORE_DIR}/renderer/command/*/*.cpp"
    "${YUZU_AUDIO_CORE_DIR}/sink/*.cpp"
)
list(FILTER YUZU_AUDIO_DSP_SOURCES EXCLUDE REGEX ".*/sdl_sink\\.cpp$")
list(FILTER YUZU_AUDIO_DSP_SOURCES EXCLUDE REGEX ".*/oboe_sink\\.cpp$")

add_library(nxemu-audio SHARED ${NXEMU_AUDIO_SOURCES} ${YUZU_AUDIO_DSP_SOURCES})

if(ENABLE_SDL)
    target_sources(nxemu-audio PRIVATE "${YUZU_AUDIO_CORE_DIR}/sink/sdl_sink.cpp")
    target_compile_definitions(nxemu-audio PRIVATE HAVE_SDL)
    target_link_libraries(nxemu-audio PRIVATE SDL3::SDL3)
endif()

target_include_directories(nxemu-audio PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    # Header-only result and error codes the command headers share with the operating system
    ${CMAKE_SOURCE_DIR}/src/nxemu-os
    ${CMAKE_SOURCE_DIR}/external
    ${CMAKE_SOURCE_DIR}/external/boost
    ${CMAKE_SOURCE_DIR}/external/fmt/include
    ${CMAKE_SOURCE_DIR}/external/opus/include
    ${CMAKE_BINARY_DIR}/generated
)

target_compile_definitions(nxemu-audio PRIVATE
    HAVE_CUBEB=1
    NOMINMAX
)

target_link_libraries(nxemu-audio PRIVATE
    common
    yuzu_common
    yuzu_module_setup
    fmt::fmt
    Opus::opus
    cubeb
)

create_target_directory_groups(nxemu-audio)

if(ANDROID)
    target_link_libraries(nxemu-audio PRIVATE log)
elseif(APPLE)
    # sink/speaker_layout.cpp reads the host speaker layout.
    target_link_libraries(nxemu-audio PRIVATE
        "-framework AudioToolbox" "-framework CoreAudio" "-framework CoreFoundation")
    # The module is copied two levels below Contents/Frameworks in the app.
    set_property(TARGET nxemu-audio APPEND PROPERTY BUILD_RPATH "@loader_path/../..")
elseif(WIN32)
    target_link_libraries(nxemu-audio PRIVATE ksuser ole32 winmm)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(nxemu-audio PRIVATE ${CMAKE_DL_LIBS})
    # The module is copied to modules/audio beside the executable,
    # two levels below the bundled SDL.
    set_property(TARGET nxemu-audio APPEND PROPERTY BUILD_RPATH "$ORIGIN/../..")
endif()

if(ANDROID OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(nxemu-audio PRIVATE "LINKER:-Bsymbolic")
endif()

set_property(TARGET nxemu-audio PROPERTY POSITION_INDEPENDENT_CODE ON)

nxemu_set_module_output(nxemu-audio audio)
