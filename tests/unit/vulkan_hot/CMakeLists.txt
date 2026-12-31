add_executable(test_vulkan_hot main.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/dirty_flags.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/renderer_vulkan/vk_state_tracker.cpp")
target_link_libraries(test_vulkan_hot PRIVATE nxemu_shader_profile_test_sources)
nxemu_unit_test(test_vulkan_hot LINUX)
