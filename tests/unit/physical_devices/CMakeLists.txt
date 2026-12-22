add_executable(test_physical_devices physical_devices.cpp)
target_include_directories(test_physical_devices PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_physical_devices PRIVATE Vulkan::Headers fmt::fmt)
nxemu_unit_test(test_physical_devices LINUX)
