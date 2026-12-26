# Demote reordering, signed overflow, coverage mask and constant buffer index bounds.
add_executable(test_shader_translation_limits limits.cpp)
target_include_directories(test_shader_translation_limits PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_shader_translation_limits PRIVATE nxemu_test_support shader_recompiler
    yuzu_common)
nxemu_unit_test(test_shader_translation_limits)
