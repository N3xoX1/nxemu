find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(extracted "${CMAKE_CURRENT_BINARY_DIR}/extracted")
add_custom_command(OUTPUT "${extracted}/handle_sync_request.inc" "${extracted}/complete_sync_request.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract.py"
        "${CMAKE_SOURCE_DIR}" "${extracted}"
    DEPENDS extract.py
        "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/hle/service/service.cpp"
        "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/hle/service/server_manager.cpp"
    VERBATIM)
add_executable(test_hle_close_request close_request.cpp
    "${extracted}/handle_sync_request.inc" "${extracted}/complete_sync_request.inc")
target_include_directories(test_hle_close_request PRIVATE "${extracted}" "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os")
target_compile_features(test_hle_close_request PRIVATE cxx_std_20)
target_link_libraries(test_hle_close_request PRIVATE nxemu_test_support)
if(NOT MSVC)
    target_compile_options(test_hle_close_request PRIVATE
        -O1 -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(test_hle_close_request PRIVATE -fsanitize=address,undefined)
endif()
nxemu_unit_test(test_hle_close_request LINUX)
