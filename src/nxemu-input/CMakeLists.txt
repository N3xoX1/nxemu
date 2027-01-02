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
    input_controller_output.cpp
    input_controller_state.cpp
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
    threadsafe_queue.h
    vibration_filter.h
)

set(STRICT_CONVERSION_SOURCES
    drivers/keyboard.cpp
    drivers/keyboard.h
    drivers/mouse.cpp
    drivers/mouse.h
    drivers/touch_screen.cpp
    drivers/touch_screen.h
    drivers/virtual_amiibo.cpp
    drivers/virtual_amiibo.h
    drivers/virtual_gamepad.cpp
    drivers/virtual_gamepad.h
    stick_from_buttons.cpp
    stick_from_buttons.h
    device_interface.h
    input_engine.cpp
    input_engine.h
    input_mapping.cpp
    input_mapping.h
    param_package.cpp
    param_package.h
    input_poller.cpp
    input_poller.h
)

if(ENABLE_SDL)
    list(APPEND STRICT_CONVERSION_SOURCES
        joycon/joycon.cpp
        joycon/joycon.h
        drivers/sdl_driver.cpp
        drivers/sdl_driver.h
        joycon/joycon_driver.cpp
        joycon/joycon_driver.h
        joycon/calibration.cpp
        joycon/calibration.h
        joycon/common_protocol.cpp
        joycon/common_protocol.h
        joycon/generic_functions.cpp
        joycon/generic_functions.h
        joycon/irs.cpp
        joycon/irs.h
        joycon/joycon_types.h
        joycon/nfc.cpp
        joycon/nfc.h
        joycon/poller.cpp
        joycon/poller.h
        joycon/ringcon.cpp
        joycon/ringcon.h
        joycon/rumble.cpp
        joycon/rumble.h
    )
endif()

if(ENABLE_LIBUSB)
    list(APPEND STRICT_CONVERSION_SOURCES
        drivers/gc_adapter.cpp
        drivers/gc_adapter.h
    )
endif()

if(ANDROID)
    list(APPEND STRICT_CONVERSION_SOURCES
        drivers/android.cpp
        drivers/android.h
    )
endif()

add_library(nxemu-input SHARED ${NXEMU_INPUT_SOURCES} ${STRICT_CONVERSION_SOURCES})

# Only these sources are known to be free of lossy conversions
if(MSVC)
    set_source_files_properties(${STRICT_CONVERSION_SOURCES} PROPERTIES COMPILE_OPTIONS "/we4242;/we4254;/we4800")
else()
    set_source_files_properties(${STRICT_CONVERSION_SOURCES} PROPERTIES COMPILE_OPTIONS "-Werror=conversion")
endif()

target_include_directories(nxemu-input PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/external
    ${CMAKE_BINARY_DIR}/generated
)

target_compile_definitions(nxemu-input PRIVATE
    NOMINMAX
)

target_link_libraries(nxemu-input PRIVATE
    yuzu_common
    module_common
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
nxemu_check_format(nxemu-input)
