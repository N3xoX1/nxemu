add_executable(test_os_timing_yield
    os_timing_yield.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/core_timing.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/hle_execution_time.cpp")
target_include_directories(test_os_timing_yield PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os"
    "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_os_timing_yield PRIVATE
    nxemu_test_support yuzu_common common fmt::fmt Threads::Threads)
nxemu_unit_test(test_os_timing_yield LINUX)
