add_executable(test_perf_stats main.cpp "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/perf_stats.cpp")
target_include_directories(test_perf_stats PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os")
target_link_libraries(test_perf_stats PRIVATE nxemu_test_support yuzu_common common)
nxemu_unit_test(test_perf_stats LINUX)
