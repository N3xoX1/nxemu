add_executable(test_texture_table_rescale rescaled_views.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_settings.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_enum_strings.cpp")
target_include_directories(test_texture_table_rescale PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-video" "${CMAKE_SOURCE_DIR}/src/yuzu_video_core"
    "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost")
target_link_libraries(test_texture_table_rescale PRIVATE nxemu_test_support video_core
    ${CMAKE_DL_LIBS})
nxemu_unit_test(test_texture_table_rescale)
