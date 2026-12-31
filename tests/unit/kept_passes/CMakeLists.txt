# The guest barriers of RasterizerVulkan, copied unchanged, over a fake scheduler and texture cache.
set(_guest_barriers_inc "${CMAKE_CURRENT_BINARY_DIR}/guest_barriers.inc")
add_custom_command(OUTPUT "${_guest_barriers_inc}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract.py"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/renderer_vulkan/vk_rasterizer.cpp"
        "${_guest_barriers_inc}"
    DEPENDS extract.py "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/renderer_vulkan/vk_rasterizer.cpp"
    VERBATIM)
add_executable(test_kept_passes kept_passes.cpp "${_guest_barriers_inc}")
target_include_directories(test_kept_passes PRIVATE "${CMAKE_CURRENT_BINARY_DIR}"
    "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_kept_passes PRIVATE Vulkan::Headers)
target_compile_features(test_kept_passes PRIVATE cxx_std_20)
nxemu_unit_test(test_kept_passes LINUX)
