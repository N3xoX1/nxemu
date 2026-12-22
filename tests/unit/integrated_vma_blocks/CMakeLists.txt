find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(extracted_directory "${CMAKE_CURRENT_BINARY_DIR}/extracted")
set(extracted "${extracted_directory}/allocator_create_info.inc"
    "${extracted_directory}/memory_usage.inc" "${extracted_directory}/memory_allocator.inc")
set(vulkan_common "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/vulkan_common")
add_custom_command(OUTPUT ${extracted}
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract.py"
        "${CMAKE_SOURCE_DIR}" "${extracted_directory}"
    DEPENDS extract.py "${vulkan_common}/vulkan_device.cpp"
        "${vulkan_common}/vulkan_memory_allocator.cpp"
    VERBATIM)
add_executable(test_integrated_vma_blocks integrated_vma_blocks.cpp ${extracted})
target_include_directories(test_integrated_vma_blocks PRIVATE "${extracted_directory}"
    "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_integrated_vma_blocks PRIVATE Vulkan::Headers
    GPUOpen::VulkanMemoryAllocator)
nxemu_unit_test(test_integrated_vma_blocks LINUX)
