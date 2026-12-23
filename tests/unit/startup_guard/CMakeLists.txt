add_executable(test_startup_guard startup_guard.cpp)
target_include_directories(test_startup_guard PRIVATE "${CMAKE_SOURCE_DIR}/src")
nxemu_unit_test(test_startup_guard LINUX)
