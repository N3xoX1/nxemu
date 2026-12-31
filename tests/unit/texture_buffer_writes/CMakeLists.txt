# The check that keeps early work from reading texture buffers written in the same submission.
set(_texture_buffer_writes_inc "${CMAKE_CURRENT_BINARY_DIR}/texture_buffer_writes.inc")
add_custom_command(OUTPUT "${_texture_buffer_writes_inc}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract.py"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/buffer_cache/buffer_cache.h"
        "${_texture_buffer_writes_inc}"
    DEPENDS extract.py "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/buffer_cache/buffer_cache.h"
    VERBATIM)
add_executable(test_texture_buffer_writes texture_buffer_writes.cpp
    "${_texture_buffer_writes_inc}")
target_include_directories(test_texture_buffer_writes PRIVATE "${CMAKE_CURRENT_BINARY_DIR}"
    "${CMAKE_SOURCE_DIR}/src")
target_compile_features(test_texture_buffer_writes PRIVATE cxx_std_20)
nxemu_unit_test(test_texture_buffer_writes LINUX)
