add_executable(test_audio_gain main.cpp)
target_include_directories(test_audio_gain PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_features(test_audio_gain PRIVATE cxx_std_20)
nxemu_unit_test(test_audio_gain LINUX)
