if(WIN32)
    # Not nxemu_test_support, which replaces the log.
    add_executable(test_crash_log crash_log.cpp "${CMAKE_SOURCE_DIR}/tests/common/assert_stubs.cpp")
    target_include_directories(test_crash_log PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_link_libraries(test_crash_log PRIVATE nxemu_core yuzu_common fmt::fmt)
    nxemu_unit_test(test_crash_log)
endif()
