add_executable(test_nvn_function_scanner
    nvn_function_scanner.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/loader/nvn_function_scanner.cpp")
target_include_directories(test_nvn_function_scanner PRIVATE "${CMAKE_SOURCE_DIR}/src/nxemu-loader")
if(NOT MSVC)
    target_compile_options(test_nvn_function_scanner PRIVATE
        -O1 -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(test_nvn_function_scanner PRIVATE -fsanitize=address,undefined)
endif()
nxemu_unit_test(test_nvn_function_scanner LINUX)

add_executable(test_find_nvn_setting
    find_nvn_setting.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/loader_settings.cpp")
target_include_directories(test_find_nvn_setting PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_find_nvn_setting PRIVATE nxemu_core common yuzu_common)
nxemu_unit_test(test_find_nvn_setting LINUX)
