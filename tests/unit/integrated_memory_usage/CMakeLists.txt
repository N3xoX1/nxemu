find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(extracted "${CMAKE_CURRENT_BINARY_DIR}/extracted/get_device_memory_usage.inc")
add_custom_command(OUTPUT "${extracted}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract.py"
        "${CMAKE_SOURCE_DIR}" "${extracted}"
    DEPENDS extract.py "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/vulkan_common/vulkan_device.cpp"
    VERBATIM)
add_executable(test_integrated_memory_usage integrated_memory_usage.cpp "${extracted}"
    "${CMAKE_SOURCE_DIR}/src/common/system_memory.cpp")
target_include_directories(test_integrated_memory_usage PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/extracted" "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_integrated_memory_usage PRIVATE Vulkan::Headers)
nxemu_unit_test(test_integrated_memory_usage LINUX)
