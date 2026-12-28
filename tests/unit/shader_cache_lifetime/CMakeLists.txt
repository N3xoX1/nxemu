add_executable(test_shader_cache_lifetime lifetime.cpp)
target_include_directories(test_shader_cache_lifetime PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core"
    "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/boost")
add_dependencies(test_shader_cache_lifetime video_core yuzu_common common)
target_link_libraries(test_shader_cache_lifetime PRIVATE
    nxemu_test_support
    $<TARGET_FILE:video_core>
    shader_recompiler
    $<TARGET_FILE:yuzu_common>
    $<TARGET_FILE:common>
    fmt bc_decoder stb_dxt Threads::Threads)
nxemu_unit_test(test_shader_cache_lifetime)
