cmake_minimum_required(VERSION 3.18)
project(nxemu-input LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(NXEMU_INPUT_SOURCES
    nxemu-input.cpp
    input_console.cpp
    input_console.h
    input_controller.cpp
    input_controller.h
    input_converter.cpp
    input_converter.h
    input_devices.cpp
    input_devices.h
    input_manager.cpp
    input_manager.h
    input_settings.cpp
    input_settings.h
    input_settings_identifiers.h
    motion_input.cpp
    motion_input.h
)

add_library(nxemu-input SHARED ${NXEMU_INPUT_SOURCES})

target_include_directories(nxemu-input PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/external
    ${CMAKE_SOURCE_DIR}/external/boost
    ${CMAKE_BINARY_DIR}/generated
)

target_compile_definitions(nxemu-input PRIVATE
    NOMINMAX
    BOOST_ALL_NO_LIB
)

target_link_libraries(nxemu-input PRIVATE
    input_common
    yuzu_common
    common
    fmt::fmt
)

if(ANDROID)
    target_link_libraries(nxemu-input PRIVATE log android)
elseif(APPLE)
    # The module is copied two levels below Contents/Frameworks in the app.
    set_property(TARGET nxemu-input APPEND PROPERTY BUILD_RPATH "@loader_path/../..")
elseif(WIN32)
    target_link_libraries(nxemu-input PRIVATE ws2_32)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # The module is copied to modules/input beside the executable,
    # two levels below the bundled SDL.
    set_property(TARGET nxemu-input APPEND PROPERTY BUILD_RPATH "$ORIGIN/../..")
endif()

if(ANDROID OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(nxemu-input PRIVATE "LINKER:-Bsymbolic")
endif()

set_property(TARGET nxemu-input PROPERTY POSITION_INDEPENDENT_CODE ON)

nxemu_set_module_output(nxemu-input input)
