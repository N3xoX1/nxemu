if(APPLE)
    add_executable(test_metal_mk1_fixes
        metal_mk1_fixes.cpp
        "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_settings.cpp"
        "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_enum_strings.cpp")
    target_include_directories(test_metal_mk1_fixes PRIVATE
        "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core"
        "${CMAKE_SOURCE_DIR}/src/nxemu-video"
        "${CMAKE_SOURCE_DIR}/external/fmt/include"
        "${CMAKE_SOURCE_DIR}/external/boost")
    target_link_libraries(test_metal_mk1_fixes PRIVATE
        nxemu_test_support video_core shader_recompiler sirit yuzu_common common fmt
        bc_decoder stb_dxt ${CMAKE_DL_LIBS})
    nxemu_unit_test(test_metal_mk1_fixes)
endif()
