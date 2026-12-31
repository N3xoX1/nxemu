add_executable(test_frame_pacing main.cpp)
target_include_directories(test_frame_pacing PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_features(test_frame_pacing PRIVATE cxx_std_20)
nxemu_unit_test(test_frame_pacing LINUX)
