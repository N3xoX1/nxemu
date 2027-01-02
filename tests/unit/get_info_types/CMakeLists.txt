add_executable(test_get_info_types get_info_types.cpp $<TARGET_OBJECTS:nxemu-os>)
target_include_directories(test_get_info_types PRIVATE
    $<TARGET_PROPERTY:nxemu-os,INCLUDE_DIRECTORIES>)
target_compile_definitions(test_get_info_types PRIVATE
    $<TARGET_PROPERTY:nxemu-os,COMPILE_DEFINITIONS>)
target_compile_features(test_get_info_types PRIVATE cxx_std_20)
target_link_libraries(test_get_info_types PRIVATE $<TARGET_PROPERTY:nxemu-os,LINK_LIBRARIES>)
nxemu_unit_test(test_get_info_types)
