# BCAT directory and file names end at their first NUL.
add_executable(test_bcat_names names.cpp)
target_include_directories(test_bcat_names PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os" "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_bcat_names PRIVATE nxemu_test_support yuzu_common common fmt::fmt)
nxemu_unit_test(test_bcat_names)
