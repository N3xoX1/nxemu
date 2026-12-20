# Storage image sampled types follow their declared formats; image capabilities go with the types.
add_executable(test_spirv_image_types image_types.cpp)
target_include_directories(test_spirv_image_types PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_spirv_image_types PRIVATE nxemu_test_support shader_recompiler yuzu_common)
nxemu_unit_test(test_spirv_image_types)
