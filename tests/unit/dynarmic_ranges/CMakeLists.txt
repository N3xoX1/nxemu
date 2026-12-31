add_executable(test_dynarmic_ranges ranges.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-cpu/dynarmic/backend/block_range_information.cpp")
target_include_directories(test_dynarmic_ranges PRIVATE "${CMAKE_SOURCE_DIR}/src/nxemu-cpu"
    "${CMAKE_SOURCE_DIR}/external/boost" "${CMAKE_SOURCE_DIR}/external/robin-map/include")
target_link_libraries(test_dynarmic_ranges PRIVATE fmt merry::mcl)
nxemu_unit_test(test_dynarmic_ranges LINUX)
