add_executable(test_zstd_call_scanner
    zstd_call_scanner.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/loader/function_hook_patcher.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/loader/zstd_call_scanner.cpp")
target_include_directories(test_zstd_call_scanner PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader")
nxemu_unit_test(test_zstd_call_scanner LINUX)
