# Which states of a game are kept when a new one is saved.
add_executable(test_save_states save_states.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu/ui/library/save_states.cpp")
target_include_directories(test_save_states PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_features(test_save_states PRIVATE cxx_std_20)
target_link_libraries(test_save_states PRIVATE nxemu_test_support common yuzu_common Threads::Threads)
nxemu_unit_test(test_save_states LINUX)
