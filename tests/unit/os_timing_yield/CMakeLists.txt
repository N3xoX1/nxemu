add_executable(test_os_timing_yield
    os_timing_yield.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/core_timing.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/hle_execution_time.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/wall_clock.cpp")
target_include_directories(test_os_timing_yield PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os"
    "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_os_timing_yield PRIVATE
    nxemu_test_support yuzu_common common fmt::fmt Threads::Threads)
if(ARCHITECTURE_x86_64)
    target_sources(test_os_timing_yield PRIVATE
        "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/x64/cpu_wait.cpp"
        "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/x64/native_clock.cpp")
endif()
if(ARCHITECTURE_arm64)
    target_sources(test_os_timing_yield PRIVATE "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/arm64/native_clock.cpp")
endif()
if(WIN32)
    target_sources(test_os_timing_yield PRIVATE
        "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/windows/timer_resolution.cpp")
    target_link_libraries(test_os_timing_yield PRIVATE ntdll)
endif()
nxemu_unit_test(test_os_timing_yield LINUX)
