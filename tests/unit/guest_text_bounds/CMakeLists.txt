# Binder parcels, hexadecimal text and IPSwitch patches that end too early.
add_executable(test_guest_text_bounds bounds.cpp
    "${CMAKE_SOURCE_DIR}/tests/common/support_stubs.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/ips_layer.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs_vector.cpp")
target_include_directories(test_guest_text_bounds PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_guest_text_bounds PRIVATE yuzu_common common fmt::fmt)
if(NOT MSVC)
    target_compile_options(test_guest_text_bounds PRIVATE
        -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(test_guest_text_bounds PRIVATE -fsanitize=address,undefined)
endif()
nxemu_unit_test(test_guest_text_bounds)
