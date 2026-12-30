cmake_minimum_required(VERSION 3.22)

# Allow CPU comparisons on a second machine without building the renderer.
get_filename_component(nx_root "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    project(nxemu_texture_swizzle LANGUAGES CXX)
    enable_testing()
    add_library(nxemu_test_support OBJECT "${nx_root}/tests/common/support_stubs.cpp")
    target_include_directories(nxemu_test_support PRIVATE "${nx_root}/src"
        "${nx_root}/external/fmt/include")
    target_compile_definitions(nxemu_test_support PRIVATE FMT_HEADER_ONLY)
    target_compile_features(nxemu_test_support PRIVATE cxx_std_20)
endif()

add_executable(test_texture_swizzle texture_swizzle.cpp
    "${nx_root}/src/yuzu_video_core/textures/decoders.cpp")
target_include_directories(test_texture_swizzle PRIVATE "${nx_root}/src"
    "${nx_root}/external/fmt/include")
target_compile_features(test_texture_swizzle PRIVATE cxx_std_20)
target_link_libraries(test_texture_swizzle PRIVATE nxemu_test_support)
if(TARGET common)
    target_link_libraries(test_texture_swizzle PRIVATE common)
endif()
if(COMMAND nxemu_unit_test)
    nxemu_unit_test(test_texture_swizzle LINUX)
else()
    add_test(NAME test_texture_swizzle COMMAND test_texture_swizzle)
endif()

# Run sequentially, with a fresh process for each cached kernel selection.
add_custom_target(benchmark_texture_swizzle
    COMMAND "${CMAKE_COMMAND}" -E env NXEMU_SWIZZLE_SIMD=default
        $<TARGET_FILE:test_texture_swizzle> --benchmark
    COMMAND "${CMAKE_COMMAND}" -E env NXEMU_SWIZZLE_SIMD=avx2
        $<TARGET_FILE:test_texture_swizzle> --benchmark
    COMMAND "${CMAKE_COMMAND}" -E env NXEMU_SWIZZLE_SIMD=avx512
        $<TARGET_FILE:test_texture_swizzle> --benchmark
    DEPENDS test_texture_swizzle USES_TERMINAL VERBATIM)
