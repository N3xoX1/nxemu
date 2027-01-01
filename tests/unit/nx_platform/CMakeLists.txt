add_executable(test_nx_platform nx_platform.cpp $<TARGET_OBJECTS:nxemu-loader>)
target_include_directories(test_nx_platform PRIVATE
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader"
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_BINARY_DIR}/generated"
    "${CMAKE_SOURCE_DIR}/external/boost")
target_compile_definitions(test_nx_platform PRIVATE NOMINMAX BOOST_ALL_NO_LIB)
target_compile_features(test_nx_platform PRIVATE cxx_std_20)
target_link_libraries(test_nx_platform PRIVATE common yuzu_common module_common fmt::fmt lz4 minizip::minizip nx_tzdb zstd::zstd)
nxemu_unit_test(test_nx_platform)
