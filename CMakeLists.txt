cmake_minimum_required(VERSION 3.22)

# Let CMake select /Zi or /Z7 for MSVC, including cached compilations.
if(POLICY CMP0141)
    cmake_policy(SET CMP0141 NEW)
    set(CMAKE_POLICY_DEFAULT_CMP0141 NEW)
endif()

# Match the minimum supported by the bundled MoltenVK runtime, instead of
# silently targeting the macOS version of the developer's machine.
if(CMAKE_HOST_APPLE AND NOT CMAKE_TOOLCHAIN_FILE AND
   (NOT CMAKE_SYSTEM_NAME OR CMAKE_SYSTEM_NAME STREQUAL "Darwin") AND
   NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS version" FORCE)
endif()

project(nxemu)

option(NXEMU_ENABLE_INTEL_CMAA2 "Build Intel CMAA2 Vulkan AA" ON)
if (NXEMU_ENABLE_INTEL_CMAA2)
    add_compile_definitions(NXEMU_ENABLE_INTEL_CMAA2=1)
endif()

# Make opt-in tests in subdirectories discoverable from the build root.
enable_testing()
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(APPLE)
    if(CMAKE_OSX_DEPLOYMENT_TARGET VERSION_LESS "12.0")
        message(FATAL_ERROR "The bundled MoltenVK runtime requires macOS 12.0 or newer")
    endif()
    enable_language(OBJC OBJCXX)
endif()

if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build configuration" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)
endif()

find_package(Threads REQUIRED)

if(NOT ANDROID)
    option(ENABLE_SDL "Use SDL for controller input and audio output" ON)
    option(ENABLE_LIBUSB "Enable direct GameCube USB adapter input" ON)
endif()
if(APPLE)
    # Use Boost.Container for overlapping ICL interval lookups on libc++.
    add_compile_definitions(ICL_USE_BOOST_MOVE_IMPLEMENTATION)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(ANDROID)
    # NDK r26 defaults to 4 KiB ELF alignment. Also allow Android devices
    # using 16 KiB host pages; the guest's 4 KiB pages remain unchanged.
    add_link_options("LINKER:-z,max-page-size=16384" "LINKER:-z,common-page-size=16384")
endif()

option(NXEMU_ENABLE_PERF_CAPTURE_INSTRUMENTATION
       "Enable performance capture instrumentation" OFF)
if(NXEMU_ENABLE_PERF_CAPTURE_INSTRUMENTATION)
    add_compile_definitions(NXEMU_ENABLE_PERF_CAPTURE_INSTRUMENTATION=1)
else()
    add_compile_definitions(NXEMU_ENABLE_PERF_CAPTURE_INSTRUMENTATION=0)
endif()

# ============================================================
# Architecture detection
# ============================================================
set(NXEMU_TARGET_PROCESSOR "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    list(LENGTH CMAKE_OSX_ARCHITECTURES _nxemu_arch_count)
    if(_nxemu_arch_count GREATER 1)
        message(FATAL_ERROR "Build each macOS architecture separately: the JIT backend is architecture-specific")
    endif()
    list(GET CMAKE_OSX_ARCHITECTURES 0 NXEMU_TARGET_PROCESSOR)
endif()
if(NXEMU_TARGET_PROCESSOR MATCHES "aarch64|arm64|ARM64")
    set(ARCHITECTURE_arm64 TRUE)
    set(ARCHITECTURE "arm64")
    set(NXEMU_PLATFORM_DIR "arm64")
    add_compile_definitions(ARCHITECTURE_arm64=1)
elseif(NXEMU_TARGET_PROCESSOR MATCHES "x86_64|AMD64|amd64")
    add_compile_definitions(ARCHITECTURE_x86_64=1)
    set(ARCHITECTURE_x86_64 TRUE)
    set(ARCHITECTURE "x86_64")
    set(NXEMU_PLATFORM_DIR "x64")
else()
    set(NXEMU_PLATFORM_DIR "${NXEMU_TARGET_PROCESSOR}")
endif()

# CMake modules
# ============================================================
list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/src/cmake/modules")
include("${CMAKE_SOURCE_DIR}/src/cmake/modules/create_target_directory_groups.cmake")
include(nxemu_msvc)
include(nxemu_output_directories)
include(nxemu_ccache)
include(nxemu_check_format)
include(nxemu_lto)
include(nxemu_pgo)
include(nxemu_line_tables)

set(NXEMU_COMPILE_JOBS "" CACHE STRING "Optional maximum concurrent Ninja compile jobs")
if(NXEMU_COMPILE_JOBS)
    if(NOT NXEMU_COMPILE_JOBS MATCHES "^[1-9][0-9]*$")
        message(FATAL_ERROR "NXEMU_COMPILE_JOBS must be a positive integer")
    endif()
    if(CMAKE_GENERATOR MATCHES "Ninja")
        set_property(GLOBAL APPEND PROPERTY JOB_POOLS nxemu_compile=${NXEMU_COMPILE_JOBS})
        set(CMAKE_JOB_POOL_COMPILE nxemu_compile)
    endif()
endif()

# ============================================================
# Version
# ============================================================
set(VERSION_SOURCE_DIR "${CMAKE_SOURCE_DIR}")
set(VERSION_OUTPUT_DIR "${CMAKE_BINARY_DIR}/generated")
set(VERSION_MODULES nxemu-audio nxemu-core nxemu-cpu nxemu-input nxemu-loader nxemu-os nxemu-video)
include(generate_version_header)

set(_nxemu_version_headers)
foreach(_module IN LISTS VERSION_MODULES)
    list(APPEND _nxemu_version_headers "${VERSION_OUTPUT_DIR}/${_module}/version.h")
endforeach()
string(REPLACE ";" "," _nxemu_version_modules "${VERSION_MODULES}")
set(_nxemu_version_git)
if(GIT_EXECUTABLE)
    set(_nxemu_version_git "-DGIT_EXECUTABLE=${GIT_EXECUTABLE}")
endif()
add_custom_target(nxemu_version ALL
    COMMAND ${CMAKE_COMMAND}
        "-DVERSION_SOURCE_DIR=${VERSION_SOURCE_DIR}"
        "-DVERSION_OUTPUT_DIR=${VERSION_OUTPUT_DIR}"
        "-DVERSION_MODULES=${_nxemu_version_modules}"
        ${_nxemu_version_git}
        "-DANDROID=${ANDROID}"
        -P "${CMAKE_SOURCE_DIR}/src/cmake/modules/generate_version_header.cmake"
    BYPRODUCTS ${_nxemu_version_headers}
    VERBATIM)

# ============================================================
# Include directories
# ============================================================
include_directories(${CMAKE_BINARY_DIR}/generated)

# external
# ============================================================
add_subdirectory(external)
nxemu_enable_line_tables()

# ============================================================
# Include source code
# ============================================================
if(WIN32)
    add_compile_definitions(NOMINMAX BOOST_ALL_NO_LIB)
endif()
add_subdirectory(src/3rd_party/lz4)
add_subdirectory(src/3rd_party/bc_decoder)
add_subdirectory(src/3rd_party/nx_tzdb)
if(NOT ANDROID)
    add_subdirectory(src/3rd_party/discord-rpc)
endif()
add_subdirectory(src/common)
add_subdirectory(src/network)
add_subdirectory(src/yuzu_common)
add_subdirectory(src/module_common)
add_subdirectory(src/yuzu_shader_recompiler)
add_subdirectory(src/yuzu_video_core)
add_subdirectory(src/nxemu-audio)
add_subdirectory(src/nxemu-core)
add_subdirectory(src/nxemu-cpu)
add_subdirectory(src/nxemu-input)
add_subdirectory(src/nxemu-loader)
add_subdirectory(src/nxemu-os)
add_subdirectory(src/nxemu-video)
nxemu_enable_pgo(nxemu-cpu)
nxemu_enable_pgo(nxemu-video video_core shader_recompiler)
nxemu_enable_pgo(nxemu-os)
if(ANDROID)
    add_subdirectory(src/android/app/src/main/jni)
endif()
if(NOT ANDROID)
    add_subdirectory(src/nxemu)
    nxemu_keep_lto_objects(nxemu nxemu-audio nxemu-cpu nxemu-input nxemu-loader nxemu-os nxemu-video)
    if(WIN32)
        add_subdirectory(src/nxemu-gpureplay)
    endif()
    # Visual Studio starts the emulator, not ALL_BUILD.
    set_property(DIRECTORY "${CMAKE_SOURCE_DIR}" PROPERTY VS_STARTUP_PROJECT nxemu)
endif()

option(NXEMU_BUILD_TESTS "Build the tests in tests/" OFF)
if(NXEMU_BUILD_TESTS)
    add_subdirectory(tests)
endif()

# These targets correspond to projects that import platform.props in nxemu.sln.
# Do not propagate /GS- to additional dependency targets, examples or tests.
if(MSVC)
    foreach(_target nxemu nxemu_ui nxemu_core nxemu-audio nxemu-cpu nxemu-input nxemu-loader nxemu-os nxemu-video
            common network yuzu_common shader_recompiler video_core
            ui_packer bc_decoder discord-rpc lz4 stb_dxt
            fmt nxemu_libusb SDL3-shared rmlui_core freetype enet mcl opus sirit
            libzstd_static zlibstatic minizip Zydis Zycore cubeb speex ooz)
        nxemu_apply_legacy_stack_settings(${_target})
    endforeach()
    unset(_target)
endif()
