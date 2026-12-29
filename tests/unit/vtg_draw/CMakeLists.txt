# Sizes and description of a draw whose vertex and geometry stages run as compute.
add_executable(test_vtg_draw vtg_draw.cpp)
target_include_directories(test_vtg_draw PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/boost" "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_vtg_draw PRIVATE fmt)
target_compile_features(test_vtg_draw PRIVATE cxx_std_20)
nxemu_unit_test(test_vtg_draw LINUX)
