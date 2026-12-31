# The Android branch of TurboMode, copied unchanged, over a fake adrenotools.
set(_turbo_mode_inc "${CMAKE_CURRENT_BINARY_DIR}/turbo_mode.inc")
add_custom_command(OUTPUT "${_turbo_mode_inc}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract.py"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/renderer_vulkan/vk_turbo_mode.cpp"
        "${_turbo_mode_inc}"
    DEPENDS extract.py "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/renderer_vulkan/vk_turbo_mode.cpp"
    VERBATIM)
add_executable(test_clock_request clock_request.cpp "${_turbo_mode_inc}")
target_include_directories(test_clock_request PRIVATE "${CMAKE_CURRENT_BINARY_DIR}"
    "${CMAKE_SOURCE_DIR}/src")
target_compile_features(test_clock_request PRIVATE cxx_std_20)
nxemu_unit_test(test_clock_request LINUX)
