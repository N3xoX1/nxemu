# The archive and the file of save states: round trips, versions, and damaged or foreign files.
add_executable(test_state_archive state_archive.cpp)
target_include_directories(test_state_archive PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_features(test_state_archive PRIVATE cxx_std_20)
target_link_libraries(test_state_archive PRIVATE nxemu_test_support common Threads::Threads)
nxemu_unit_test(test_state_archive LINUX)
