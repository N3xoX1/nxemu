# Order of the uploads that leave the main command buffer: ranges, merging and a fuzzer.
add_executable(test_upload_order upload_order.cpp)
target_include_directories(test_upload_order PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_features(test_upload_order PRIVATE cxx_std_20)
nxemu_unit_test(test_upload_order LINUX)
