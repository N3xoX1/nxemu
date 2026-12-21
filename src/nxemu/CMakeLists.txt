option(NXEMU_MACOS_BUNDLE "Build NxEmu as a macOS application bundle" ON)

# The interface derives from RmlUi's classes.
nxemu_enable_rtti()

add_subdirectory(ui)

option(NXEMU_BUILD_UI_SETTINGS_TESTS "Test frontend settings after removing the legacy UI" OFF)
if(NXEMU_BUILD_UI_SETTINGS_TESTS)
    add_executable(nxemu_ui_settings_tests
        settings/ui_settings_tests.cpp
        settings/ui_settings.cpp)
    target_include_directories(nxemu_ui_settings_tests PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_link_libraries(nxemu_ui_settings_tests PRIVATE nxemu_core common yuzu_common)
    add_test(NAME nxemu_ui_settings COMMAND nxemu_ui_settings_tests)
    set_property(TEST nxemu_ui_settings APPEND PROPERTY LABELS linux_ci)

    add_executable(nxemu_cli_options_tests
        cli_options_tests.cpp
        cli_options.cpp
        cli_options.h)
    target_include_directories(nxemu_cli_options_tests PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_link_libraries(nxemu_cli_options_tests PRIVATE nxemu_core common yuzu_common)
    add_dependencies(nxemu_ui_settings_tests nxemu_cli_options_tests)
    add_test(NAME nxemu_cli_options COMMAND nxemu_cli_options_tests)
    set_property(TEST nxemu_cli_options APPEND PROPERTY LABELS linux_ci)
endif()


add_executable(nxemu
    cli_options.cpp
    cli_options.h
    main.cpp
    startup_checks.cpp
    startup_checks.h
    vulkan_probe.cpp
    vulkan_probe.h
)

target_include_directories(nxemu PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/nxemu
    ${CMAKE_SOURCE_DIR}/src/nxemu-core
    ${CMAKE_SOURCE_DIR}/src/nxemu-module-spec
    ${CMAKE_SOURCE_DIR}/src/common
    ${CMAKE_SOURCE_DIR}/src/yuzu_common
    ${CMAKE_SOURCE_DIR}/external/boost
)

if(UNIX)
    target_compile_definitions(nxemu PRIVATE NXEMU_UNIX=1)
endif()

if(WIN32)
    # A windowed application: no console, and the icon and version details
    # Explorer shows.
    set_target_properties(nxemu PROPERTIES WIN32_EXECUTABLE TRUE)
    # The manifest switches the process to the UTF-8 ANSI code page, so paths
    # with non-ASCII characters work on the command line (Windows 10 1903+).
    target_sources(nxemu PRIVATE windows/nxemu.rc windows/nxemu.manifest)
endif()

target_link_libraries(nxemu PRIVATE
    nxemu_ui
    common
    yuzu_common
    nxemu_core
    fmt::fmt
    Vulkan::Headers
    Vulkan::UtilityHeaders
    ${CMAKE_DL_LIBS}
)
nxemu_set_app_output(nxemu)
add_dependencies(nxemu nxemu-loader nxemu-cpu nxemu-video nxemu-os nxemu-input nxemu-audio)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # The bundled SDL is beside the executable.
    set_property(TARGET nxemu APPEND PROPERTY BUILD_RPATH "$ORIGIN")
endif()

set(_nxemu_ui_assets "${CMAKE_CURRENT_SOURCE_DIR}/ui/assets")
# The catalogues at the root are shared with the Android build.
set(_nxemu_lang_dir "${CMAKE_SOURCE_DIR}/lang")
file(GLOB _nxemu_ui_catalogues CONFIGURE_DEPENDS "${_nxemu_lang_dir}/*.po")
add_executable(ui_packer
    ../ui_packer/ui_packer.cpp
    ../ui_packer/pe_resource_dll.cpp)
set(_nxemu_ui_pack "${CMAKE_CURRENT_BINARY_DIR}/nxemu.lang")
file(GLOB_RECURSE _nxemu_ui_pack_inputs CONFIGURE_DEPENDS "${_nxemu_ui_assets}/*")
add_custom_command(OUTPUT "${_nxemu_ui_pack}"
    COMMAND $<TARGET_FILE:ui_packer> "${_nxemu_ui_assets}"
        "${_nxemu_lang_dir}" "${_nxemu_ui_pack}"
    DEPENDS ui_packer ${_nxemu_ui_pack_inputs} ${_nxemu_ui_catalogues}
    VERBATIM)
add_custom_target(nxemu_ui_pack DEPENDS "${_nxemu_ui_pack}")
add_dependencies(nxemu nxemu_ui_pack)
set_property(TARGET nxemu APPEND PROPERTY LINK_DEPENDS "${_nxemu_ui_pack}")
# Updating a translation also refreshes the files beside the executable.
set_property(TARGET nxemu APPEND PROPERTY LINK_DEPENDS ${_nxemu_ui_catalogues})

if(APPLE)
    if(NOT NXEMU_MOLTENVK_RUNTIME)
        message(FATAL_ERROR "MoltenVK runtime was not configured")
    endif()
    if(TARGET nxemu_moltenvk)
        add_dependencies(nxemu nxemu_moltenvk)
    endif()
endif()

if(APPLE AND NXEMU_MACOS_BUNDLE)
    set(_nxemu_icon "${CMAKE_CURRENT_SOURCE_DIR}/macos/nxemu.icns")
    set_target_properties(nxemu PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/macos/Info.plist.in"
        MACOSX_BUNDLE_GUI_IDENTIFIER "org.nxemu"
        MACOSX_BUNDLE_BUNDLE_NAME "NxEmu"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${VERSION_MAJOR}.${VERSION_MINOR}.${VERSION_REVISION}"
        MACOSX_BUNDLE_BUNDLE_VERSION "${VERSION_BUILD}"
        OUTPUT_NAME "NxEmu"
        BUILD_RPATH "@executable_path/../Frameworks")
    # Declare SDK 12.3: XNU then keeps x18 for the whole process, which native code execution
    # needs (guest code uses it as a scratch register). The headers stay those of the build SDK.
    target_link_options(nxemu PRIVATE "LINKER:-platform_version,macos,${CMAKE_OSX_DEPLOYMENT_TARGET},12.3")
    find_program(NXEMU_CODESIGN codesign REQUIRED)
    find_program(NXEMU_INSTALL_NAME_TOOL install_name_tool REQUIRED)
    find_program(NXEMU_OTOOL otool REQUIRED)
    set(_nxemu_bundle_script "${CMAKE_SOURCE_DIR}/src/cmake/modules/nxemu_macos_bundle.cmake")
    set(_nxemu_bundle_command ${CMAKE_COMMAND}
        "-DBUNDLE=$<TARGET_BUNDLE_DIR:nxemu>"
        "-DEXECUTABLE=$<TARGET_FILE:nxemu>"
        "-DLOADER=$<TARGET_FILE:nxemu-loader>"
        "-DCPU=$<TARGET_FILE:nxemu-cpu>"
        "-DVIDEO=$<TARGET_FILE:nxemu-video>"
        "-DOS=$<TARGET_FILE:nxemu-os>"
        "-DINPUT=$<TARGET_FILE:nxemu-input>"
        "-DAUDIO=$<TARGET_FILE:nxemu-audio>"
        "-DMOLTENVK=${NXEMU_MOLTENVK_RUNTIME}"
        "-DSDL=$<TARGET_FILE:SDL3-shared>"
        "-DASSETS=${_nxemu_ui_assets}"
        "-DLANG_DIR=${_nxemu_lang_dir}"
        "-DUI_PACK=${_nxemu_ui_pack}"
        "-DGAME_DEFAULTS=${CMAKE_SOURCE_DIR}/config/game_defaults.json"
        "-DMODS=${CMAKE_SOURCE_DIR}/external/nxemu-switch-mods"
        "-DCODESIGN=${NXEMU_CODESIGN}"
        "-DINSTALL_NAME_TOOL=${NXEMU_INSTALL_NAME_TOOL}"
        "-DOTOOL=${NXEMU_OTOOL}"
        "-DINFO_PLIST=${CMAKE_CURRENT_SOURCE_DIR}/macos/Info.plist.in"
        "-DICON=${_nxemu_icon}"
        "-DVERSION_HEADER=${VERSION_OUTPUT_DIR}/nxemu-core/version.h"
        "-DMINIMUM_MACOS=${CMAKE_OSX_DEPLOYMENT_TARGET}"
        -P "${_nxemu_bundle_script}")
    # Module-only rebuilds must refresh the app even when its own code did not change.
    # LINK_DEPENDS also covers an explicit --target nxemu build.
    set_property(TARGET nxemu APPEND PROPERTY LINK_DEPENDS
        "$<TARGET_FILE:nxemu-loader>" "$<TARGET_FILE:nxemu-cpu>"
        "$<TARGET_FILE:nxemu-video>" "$<TARGET_FILE:nxemu-os>" "$<TARGET_FILE:nxemu-input>"
        "$<TARGET_FILE:nxemu-audio>"
        "${NXEMU_MOLTENVK_RUNTIME}" "${_nxemu_bundle_script}"
        "${CMAKE_CURRENT_SOURCE_DIR}/macos/Info.plist.in" "${_nxemu_icon}")
    add_custom_command(TARGET nxemu POST_BUILD
        COMMAND ${_nxemu_bundle_command} VERBATIM
        COMMENT "Package and sign NxEmu.app with this build's modules")
    add_custom_target(nxemu_bundle ALL
        COMMAND ${_nxemu_bundle_command}
        DEPENDS nxemu
        VERBATIM
        COMMENT "Refresh NxEmu.app modules and interface files")
else()
    add_custom_command(TARGET nxemu POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_nxemu_ui_pack}" "$<TARGET_FILE_DIR:nxemu>/nxemu.lang"
        VERBATIM)
    include(nxemu_setup_environment)
    nxemu_setup_environment(nxemu)
    foreach(_module nxemu-loader nxemu-cpu nxemu-video nxemu-os nxemu-input nxemu-audio)
        if(_module STREQUAL "nxemu-os")
            set(_folder operating_system)
        else()
            string(REPLACE "nxemu-" "" _folder "${_module}")
        endif()
        set_property(TARGET nxemu APPEND PROPERTY LINK_DEPENDS "$<TARGET_FILE:${_module}>")
        add_custom_command(TARGET nxemu POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:nxemu>/modules/${_folder}"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:${_module}>" "$<TARGET_FILE_DIR:nxemu>/modules/${_folder}"
            VERBATIM)
    endforeach()
    # The interface's documents, fonts and images ship beside the executable.
    add_custom_command(TARGET nxemu POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${_nxemu_ui_assets}" "$<TARGET_FILE_DIR:nxemu>/ui"
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:nxemu>/ui/lang"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_nxemu_ui_catalogues} "$<TARGET_FILE_DIR:nxemu>/ui/lang"
        VERBATIM)
    if(APPLE)
        add_custom_command(TARGET nxemu POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${NXEMU_MOLTENVK_RUNTIME}" "$<TARGET_FILE_DIR:nxemu>/libMoltenVK.dylib"
            VERBATIM)
    endif()
endif()
