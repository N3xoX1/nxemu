# nxemu-video gets nxemu_core through video_core. Each module links these objects directly,
# so its own assert and log handlers are used and the core's are never pulled in.
add_library(module_common OBJECT
    assert_format.h
    formatter.h
    log.h
    module_log.cpp
    module_log.h
    module_setup.cpp
    module_setup.h
)

# So #include "module_common/..." resolves to src/module_common/...
target_include_directories(module_common PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_link_libraries(module_common PUBLIC common yuzu_common fmt::fmt)

create_target_directory_groups(module_common)
