add_executable(test_cpu_read_textures
    cpu_read_textures.cpp
    "${CMAKE_SOURCE_DIR}/src/common/state_archive.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/texture_cache/cpu_read_textures.cpp")
target_include_directories(test_cpu_read_textures PRIVATE "${CMAKE_SOURCE_DIR}/src")
if(NOT MSVC)
    target_compile_options(test_cpu_read_textures PRIVATE -O1 -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(test_cpu_read_textures PRIVATE -fsanitize=address,undefined)
endif()
nxemu_unit_test(test_cpu_read_textures LINUX)
