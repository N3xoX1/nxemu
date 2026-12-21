# Audio services: the audio sysmodule's side, which generates the command lists. The ADSP that runs
# them, and the host sinks, are built into nxemu-audio.
cmake_minimum_required(VERSION 3.18)

file(GLOB_RECURSE YUZU_AUDIO_CORE_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp")

list(FILTER YUZU_AUDIO_CORE_SOURCES EXCLUDE REGEX ".*/yuzu_audio_core/adsp/.*")
list(FILTER YUZU_AUDIO_CORE_SOURCES EXCLUDE REGEX ".*/yuzu_audio_core/sink/.*")
list(FILTER YUZU_AUDIO_CORE_SOURCES EXCLUDE REGEX ".*/yuzu_audio_core/renderer/command/[^/]+/.*")

add_library(yuzu_audio_core STATIC ${YUZU_AUDIO_CORE_SOURCES})

target_include_directories(yuzu_audio_core PUBLIC
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/nxemu-os
    ${CMAKE_BINARY_DIR}/generated
    ${CMAKE_SOURCE_DIR}/external/boost
    ${CMAKE_SOURCE_DIR}/external/fmt/include
    ${CMAKE_SOURCE_DIR}/external/opus/include
)

target_compile_definitions(yuzu_audio_core PUBLIC
    NOMINMAX
)

target_link_libraries(yuzu_audio_core PUBLIC
    common
    yuzu_common
    fmt::fmt
    lz4
)

# Only for the libopus error codes the decoder results carry
target_link_libraries(yuzu_audio_core PRIVATE Opus::opus)

if(ANDROID)
    target_link_libraries(yuzu_audio_core PRIVATE log)
endif()

set_property(TARGET yuzu_audio_core PROPERTY POSITION_INDEPENDENT_CODE ON)
