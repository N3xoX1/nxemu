cmake_minimum_required(VERSION 3.18)

project(nxemu-os LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

file(GLOB_RECURSE NXEMU_OS_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp"
)
# Each ssl_backend_*.cpp defines Service::SSL::CreateSSLConnectionBackend — compile exactly one.
if(ANDROID)
    list(FILTER NXEMU_OS_SOURCES EXCLUDE REGEX ".*/ssl_backend_securetransport\\.cpp$")
    list(FILTER NXEMU_OS_SOURCES EXCLUDE REGEX ".*/ssl_backend_schannel\\.cpp$")
    list(FILTER NXEMU_OS_SOURCES EXCLUDE REGEX ".*/ssl_backend_none\\.cpp$")
elseif(WIN32)
    list(FILTER NXEMU_OS_SOURCES EXCLUDE REGEX ".*/ssl_backend_(none|openssl|securetransport)\\.cpp$")
elseif(APPLE)
    list(FILTER NXEMU_OS_SOURCES EXCLUDE REGEX ".*/ssl_backend_(none|openssl|schannel)\\.cpp$")
else()
    # Linux and other Unix-like hosts: OpenSSL backend
    list(FILTER NXEMU_OS_SOURCES EXCLUDE REGEX ".*/ssl_backend_(none|securetransport|schannel)\\.cpp$")
endif()

if(NOT WIN32)
    list(FILTER NXEMU_OS_SOURCES EXCLUDE REGEX ".*/core/windows/.*\\.cpp$")
endif()
if(NOT ARCHITECTURE_x86_64)
    list(FILTER NXEMU_OS_SOURCES EXCLUDE REGEX ".*/core/x64/.*\\.cpp$")
endif()
if(NOT ARCHITECTURE_arm64)
    list(FILTER NXEMU_OS_SOURCES EXCLUDE REGEX ".*/core/arm64/.*\\.cpp$")
endif()

add_library(nxemu-os SHARED ${NXEMU_OS_SOURCES})

# hid_core keeps treating lossy conversions as errors, as it did as its own library
file(GLOB_RECURSE HID_CORE_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/hid_core/*.cpp"
)
if(MSVC)
    set_source_files_properties(${HID_CORE_SOURCES} PROPERTIES COMPILE_OPTIONS
        "/we4242;/we4244;/we4245;/we4254;/we4800")
else()
    set_source_files_properties(${HID_CORE_SOURCES} PROPERTIES COMPILE_OPTIONS
        "-Werror=conversion;-Wno-sign-conversion;-Wno-cast-function-type;$<$<CXX_COMPILER_ID:Clang>:-fsized-deallocation>")
endif()

target_sources(nxemu-os PRIVATE ${CMAKE_SOURCE_DIR}/src/3rd_party/tz/tz.cpp)

target_include_directories(nxemu-os PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src/nxemu-loader
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/external
    ${CMAKE_BINARY_DIR}/generated
    ${CMAKE_SOURCE_DIR}/src/3rd_party
    ${CMAKE_SOURCE_DIR}/src/3rd_party/stb
    ${CMAKE_SOURCE_DIR}/external/opus/include
)
# Boost is third-party; mark SYSTEM so hid_core's conversion errors do not apply to its headers.
target_include_directories(nxemu-os SYSTEM PRIVATE
    ${CMAKE_SOURCE_DIR}/external/boost
)

target_compile_definitions(nxemu-os PRIVATE
    NOMINMAX
    BOOST_ALL_NO_LIB
)

target_link_libraries(nxemu-os PRIVATE
    common
    network
    yuzu_common
    module_common
    Boost::context
    fmt::fmt
    lz4
    zstd::zstd
)

if(ANDROID)
    target_link_libraries(nxemu-os PRIVATE log)
elseif(APPLE)
    find_library(NXEMU_SECURITY_FRAMEWORK Security REQUIRED)
    find_library(NXEMU_COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
    target_link_libraries(nxemu-os PRIVATE
        "${NXEMU_SECURITY_FRAMEWORK}"
        "${NXEMU_COREFOUNDATION_FRAMEWORK}"
    )
    # The module is copied two levels below Contents/Frameworks in the app.
    set_property(TARGET nxemu-os APPEND PROPERTY BUILD_RPATH "@loader_path/../..")
elseif(WIN32)
    target_link_libraries(nxemu-os PRIVATE
        ntdll iphlpapi winmm ksuser crypt32 secur32 ws2_32)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # The module is copied to modules/operating_system beside the executable,
    # two levels below the bundled SDL.
    set_property(TARGET nxemu-os APPEND PROPERTY BUILD_RPATH "$ORIGIN/../..")
endif()

# Use BSD socket headers and TranslateIPv4(in_addr) path (Linux/macOS/Android).
if(UNIX)
    target_compile_definitions(nxemu-os PRIVATE YUZU_UNIX=1)
endif()

# 128-bit atomics used by OS networking / room code — need cmpxchg16b on x86_64.
if(ARCHITECTURE_x86_64 AND NOT MSVC)
    target_compile_options(nxemu-os PRIVATE -mcx16)
    if(NOT APPLE)
        target_link_libraries(nxemu-os PRIVATE atomic)
    endif()
endif()

set_property(TARGET nxemu-os PROPERTY POSITION_INDEPENDENT_CODE ON)

nxemu_set_module_output(nxemu-os operating_system)
