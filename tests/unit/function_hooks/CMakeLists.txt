add_executable(test_function_hook_patcher
    function_hook_patcher.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/loader/function_hook_patcher.cpp")
target_include_directories(test_function_hook_patcher PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader")
if(NOT MSVC)
    target_compile_options(test_function_hook_patcher PRIVATE -O1 -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(test_function_hook_patcher PRIVATE -fsanitize=address,undefined)
endif()
nxemu_unit_test(test_function_hook_patcher LINUX)

if(ARCHITECTURE_x86_64)
    add_executable(test_run_function_hooks
        run_function_hooks.cpp
        "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/loader/function_hook_patcher.cpp"
        "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/loader/function_hooks.cpp"
        $<TARGET_OBJECTS:nxemu-cpu>)
    target_include_directories(test_run_function_hooks PRIVATE
        "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/src/nxemu-cpu"
        "${CMAKE_SOURCE_DIR}/src/nxemu-loader")
    target_link_libraries(test_run_function_hooks PRIVATE common yuzu_common yuzu_module_setup fmt merry::mcl ${_cpu_x64_libs})
    nxemu_unit_test(test_run_function_hooks LINUX)
endif()
