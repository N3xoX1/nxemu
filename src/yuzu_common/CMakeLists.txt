add_library(yuzu_common STATIC
    address_space.cpp
    assert_format.h
    bit_field.h
    bit_util.h
    cityhash.cpp
    cityhash.h
    common_funcs.h
    common_types.h
    fs/file.cpp
    fs/file.h
    fs/filesystem_interfaces.cpp
    fs/filesystem_interfaces.h
    fs/fs.cpp
    fs/fs.h
    fs/fs_paths.h
    fs/fs_types.h
    fs/fs_util.cpp
    fs/fs_util.h
    fs/path_util.cpp
    fs/path_util.h
    hex_util.cpp
    hex_util.h
    intrusive_red_black_tree.h
    literals.h
    logging/backend.cpp
    logging/backend.h
    logging/filter.cpp
    logging/filter.h
    logging/formatter.h
    logging/log.h
    logging/log_entry.h
    logging/text_formatter.cpp
    logging/text_formatter.h
    module_setup.h
    page_table.cpp
    page_table.h
    param_package.cpp
    param_package.h
    range_sets.h
    range_sets.inc
    scope_exit.h
    socket_types.h
    steady_clock.cpp
    steady_clock.h
    string_util.cpp
    string_util.h
    swap.h
    thread.cpp
    thread.h
    thread_worker.h
    tiny_mt.h
    typed_address.h
    uuid.cpp
    uuid.h
    wall_clock.cpp
    wall_clock.h
    zstd_compression.cpp
    zstd_compression.h
)

if(ANDROID)
    target_sources(yuzu_common PRIVATE
        android/java_bridge.cpp
        android/java_bridge.h
        fs/fs_android.cpp
        fs/fs_android.h
    )
endif()

if(ARCHITECTURE_x86_64)
    target_sources(yuzu_common
        PRIVATE
            x64/cpu_detect.cpp
            x64/cpu_detect.h
            x64/native_clock.cpp
            x64/native_clock.h
            x64/rdtsc.cpp
            x64/rdtsc.h
    )
endif()

if(ARCHITECTURE_arm64)
    target_sources(yuzu_common PRIVATE
        arm64/native_clock.cpp
        arm64/native_clock.h
    )
endif()

if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  target_compile_options(yuzu_common PRIVATE
    -Werror=unreachable-code-aggressive
  )
  target_compile_definitions(yuzu_common PRIVATE
    # Clang 14 and earlier have errors when explicitly instantiating Settings::Setting
    $<$<VERSION_LESS:$<CXX_COMPILER_VERSION>,15>:CANNOT_EXPLICITLY_INSTANTIATE>
  )
endif()

# So #include "yuzu_common/..." resolves to src/yuzu_common/...
target_include_directories(yuzu_common PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_link_libraries(yuzu_common PUBLIC common Boost::headers fmt::fmt Threads::Threads)
target_link_libraries(yuzu_common PRIVATE zstd::zstd)

if(APPLE)
    find_library(YUZU_COMMON_COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
    target_link_libraries(yuzu_common PRIVATE ${YUZU_COMMON_COREFOUNDATION_FRAMEWORK})
endif()

create_target_directory_groups(yuzu_common)

# nxemu-video gets nxemu_core through video_core. Each module links these objects directly,
# so its own assert handlers are used and the core's are never pulled in.
add_library(yuzu_module_setup OBJECT
    module_setup.cpp
    module_setup.h
)
target_link_libraries(yuzu_module_setup PUBLIC yuzu_common)
