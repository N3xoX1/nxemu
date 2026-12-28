# The production Vulkan staging buffer pool over a scheduler, device and allocator without a GPU.
add_executable(test_staging_pool staging_pool.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/renderer_vulkan/vk_staging_buffer_pool.cpp")
target_include_directories(test_staging_pool BEFORE PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs" "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_staging_pool PRIVATE nxemu_test_support Vulkan::Headers)
target_compile_features(test_staging_pool PRIVATE cxx_std_20)
nxemu_unit_test(test_staging_pool LINUX)

# The common pool with the rules of each backend, driven at random against a model of its loans.
add_executable(test_staging_pool_model pool_model.cpp)
target_include_directories(test_staging_pool_model PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_staging_pool_model PRIVATE nxemu_test_support)
target_compile_features(test_staging_pool_model PRIVATE cxx_std_20)
nxemu_unit_test(test_staging_pool_model LINUX)

# RasterizerVulkan::FlushWork and FlushCommands, copied unchanged, over a fake pool and scheduler.
set(_flush_work_inc "${CMAKE_CURRENT_BINARY_DIR}/flush_work.inc")
add_custom_command(OUTPUT "${_flush_work_inc}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract.py"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/renderer_vulkan/vk_rasterizer.cpp"
        "${_flush_work_inc}"
    DEPENDS extract.py "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/renderer_vulkan/vk_rasterizer.cpp"
    VERBATIM)
add_executable(test_staging_flush_work flush_work.cpp "${_flush_work_inc}")
target_include_directories(test_staging_flush_work PRIVATE "${CMAKE_CURRENT_BINARY_DIR}"
    "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_staging_flush_work PRIVATE Vulkan::Headers)
target_compile_features(test_staging_flush_work PRIVATE cxx_std_20)
nxemu_unit_test(test_staging_flush_work LINUX)
