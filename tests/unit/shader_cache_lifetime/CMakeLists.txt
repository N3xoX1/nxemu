add_executable(test_shader_cache_lifetime lifetime.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_settings.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_enum_strings.cpp")
target_include_directories(test_shader_cache_lifetime PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core"
    "${CMAKE_SOURCE_DIR}/src/nxemu-video"
    "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/boost")
target_link_libraries(test_shader_cache_lifetime PRIVATE nxemu_test_support video_core Threads::Threads)
nxemu_unit_test(test_shader_cache_lifetime)
