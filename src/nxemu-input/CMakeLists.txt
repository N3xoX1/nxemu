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
    switch_hid_types.h
)

# Host input drivers, taken from yuzu's input_common
set(INPUT_COMMON_SOURCES
    input_common/drivers/camera.cpp
    input_common/drivers/camera.h
    input_common/drivers/keyboard.cpp
    input_common/drivers/keyboard.h
    input_common/drivers/mouse.cpp
    input_common/drivers/mouse.h
    input_common/drivers/tas_input.cpp
    input_common/drivers/tas_input.h
    input_common/drivers/touch_screen.cpp
    input_common/drivers/touch_screen.h
    input_common/drivers/udp_client.cpp
    input_common/drivers/udp_client.h
    input_common/drivers/virtual_amiibo.cpp
    input_common/drivers/virtual_amiibo.h
    input_common/drivers/virtual_gamepad.cpp
    input_common/drivers/virtual_gamepad.h
    input_common/helpers/stick_from_buttons.cpp
    input_common/helpers/stick_from_buttons.h
    input_common/helpers/touch_from_buttons.cpp
    input_common/helpers/touch_from_buttons.h
    input_common/helpers/udp_protocol.cpp
    input_common/helpers/udp_protocol.h
    input_common/input_engine.cpp
    input_common/input_engine.h
    input_common/input_mapping.cpp
    input_common/input_mapping.h
    input_common/input_poller.cpp
    input_common/input_poller.h
    input_common/main.cpp
    input_common/main.h
)

if(ENABLE_SDL)
    list(APPEND INPUT_COMMON_SOURCES
        input_common/drivers/joycon.cpp
        input_common/drivers/joycon.h
        input_common/drivers/sdl_driver.cpp
        input_common/drivers/sdl_driver.h
        input_common/helpers/joycon_driver.cpp
        input_common/helpers/joycon_driver.h
        input_common/helpers/joycon_protocol/calibration.cpp
        input_common/helpers/joycon_protocol/calibration.h
        input_common/helpers/joycon_protocol/common_protocol.cpp
        input_common/helpers/joycon_protocol/common_protocol.h
        input_common/helpers/joycon_protocol/generic_functions.cpp
        input_common/helpers/joycon_protocol/generic_functions.h
        input_common/helpers/joycon_protocol/irs.cpp
        input_common/helpers/joycon_protocol/irs.h
        input_common/helpers/joycon_protocol/joycon_types.h
        input_common/helpers/joycon_protocol/nfc.cpp
        input_common/helpers/joycon_protocol/nfc.h
        input_common/helpers/joycon_protocol/poller.cpp
        input_common/helpers/joycon_protocol/poller.h
        input_common/helpers/joycon_protocol/ringcon.cpp
        input_common/helpers/joycon_protocol/ringcon.h
        input_common/helpers/joycon_protocol/rumble.cpp
        input_common/helpers/joycon_protocol/rumble.h
    )
endif()

if(ENABLE_LIBUSB)
    list(APPEND INPUT_COMMON_SOURCES
        input_common/drivers/gc_adapter.cpp
        input_common/drivers/gc_adapter.h
    )
endif()

if(ANDROID)
    list(APPEND INPUT_COMMON_SOURCES
        input_common/drivers/android.cpp
        input_common/drivers/android.h
    )
endif()

add_library(nxemu-input SHARED ${NXEMU_INPUT_SOURCES} ${INPUT_COMMON_SOURCES})

# The drivers keep treating lossy conversions as errors, as they did in input_common
if(MSVC)
    set_source_files_properties(${INPUT_COMMON_SOURCES} PROPERTIES COMPILE_OPTIONS "/we4242;/we4254;/we4800")
else()
    set_source_files_properties(${INPUT_COMMON_SOURCES} PROPERTIES COMPILE_OPTIONS "-Werror=conversion")
endif()

target_include_directories(nxemu-input PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/external
    ${CMAKE_BINARY_DIR}/generated
)
# Boost is third-party; mark SYSTEM so the drivers' conversion errors do not apply to its headers (e.g. Asio).
target_include_directories(nxemu-input SYSTEM PRIVATE
    ${CMAKE_SOURCE_DIR}/external/boost
)

target_compile_definitions(nxemu-input PRIVATE
    NOMINMAX
    BOOST_ALL_NO_LIB
)

target_link_libraries(nxemu-input PRIVATE
    yuzu_common
    common
    fmt::fmt
)

if(ENABLE_SDL)
    target_link_libraries(nxemu-input PRIVATE SDL3::SDL3)
    target_compile_definitions(nxemu-input PRIVATE HAVE_SDL)
endif()

if(ENABLE_LIBUSB)
    target_link_libraries(nxemu-input PRIVATE libusb::usb)
    target_compile_definitions(nxemu-input PRIVATE HAVE_LIBUSB)
endif()

create_target_directory_groups(nxemu-input)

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
