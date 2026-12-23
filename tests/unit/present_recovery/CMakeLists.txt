# Present failure classes and the persistent acquire timeout recovery
add_executable(test_present_recovery recovery.cpp)
target_include_directories(test_present_recovery PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_present_recovery PRIVATE Vulkan::Headers)
nxemu_unit_test(test_present_recovery)

# Swapchain present failures injected on a real window, with the validation layer
if(NXEMU_BUILD_COPY_GPU_TESTS AND WIN32)
    add_executable(test_present_recovery_gpu gpu_win32.cpp
        "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_settings.cpp"
        "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_enum_strings.cpp")
    target_include_directories(test_present_recovery_gpu PRIVATE "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/src/nxemu-video"
        "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost")
    target_link_libraries(test_present_recovery_gpu PRIVATE nxemu_test_support video_core
        Vulkan::Headers Vulkan::UtilityHeaders GPUOpen::VulkanMemoryAllocator)
endif()
