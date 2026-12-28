# Tiled copies, DMA, software blits and syncpoints with sizes and ids the guest gives.
add_executable(test_gpu_copy_bounds bounds.cpp)
target_include_directories(test_gpu_copy_bounds PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/boost")
add_dependencies(test_gpu_copy_bounds video_core yuzu_common common)
target_link_libraries(test_gpu_copy_bounds PRIVATE nxemu_test_support
    $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common>
    fmt bc_decoder stb_dxt)
nxemu_unit_test(test_gpu_copy_bounds)
