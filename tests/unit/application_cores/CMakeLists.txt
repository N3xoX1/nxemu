find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(extracted "${CMAKE_CURRENT_BINARY_DIR}/extracted")
add_custom_command(OUTPUT "${extracted}/valid_virtual_core_id.inc" "${extracted}/thread_core_svcs.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract.py" "${CMAKE_SOURCE_DIR}" "${extracted}"
    DEPENDS extract.py "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/hle/kernel/svc/svc_thread.cpp"
    VERBATIM)
add_executable(test_application_cores application_cores.cpp "${extracted}/valid_virtual_core_id.inc" "${extracted}/thread_core_svcs.inc")
target_include_directories(test_application_cores PRIVATE "${extracted}" "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/src/nxemu-os")
target_compile_features(test_application_cores PRIVATE cxx_std_20)
target_link_libraries(test_application_cores PRIVATE nxemu_test_support)
nxemu_unit_test(test_application_cores LINUX)
