cmake_minimum_required(VERSION 3.18)
project(nxemu-loader LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

file(GLOB_RECURSE NXEMU_LOADER_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp"
)

add_library(nxemu-loader SHARED ${NXEMU_LOADER_SOURCES})

target_include_directories(nxemu-loader PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_BINARY_DIR}/generated
    ${CMAKE_SOURCE_DIR}/external/boost
)

target_compile_definitions(nxemu-loader PRIVATE
    NOMINMAX
    BOOST_ALL_NO_LIB
)

target_link_libraries(nxemu-loader PRIVATE
    common
    yuzu_common
    yuzu_module_setup
    fmt::fmt
    lz4
    minizip::minizip
    nx_tzdb
    zstd::zstd
)

set_source_files_properties(core/zbic_compression.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/external/zbic/src"
    COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:Clang,GNU>:-Wno-unused-function;-Wno-missing-declarations;-Wno-shadow>")

if(WIN32)
    target_compile_definitions(nxemu-loader PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

if(ANDROID)
    target_link_libraries(nxemu-loader PRIVATE log)
endif()

set_property(TARGET nxemu-loader PROPERTY POSITION_INDEPENDENT_CODE ON)

nxemu_set_module_output(nxemu-loader loader)
