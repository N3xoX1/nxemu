# 1x color targets with a multisampled depth buffer, sample counts of blits and clears, and quad
# indices expanded on the GPU, with the validation layer
if(NXEMU_BUILD_COPY_GPU_TESTS)
    add_executable(test_mixed_samples_gpu gpu.cpp
        "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_settings.cpp"
        "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_enum_strings.cpp")
    target_include_directories(test_mixed_samples_gpu PRIVATE "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/src/nxemu-video"
        "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost")
    target_link_libraries(test_mixed_samples_gpu PRIVATE nxemu_test_support video_core
        Vulkan::Headers Vulkan::UtilityHeaders GPUOpen::VulkanMemoryAllocator ${CMAKE_DL_LIBS})
endif()
