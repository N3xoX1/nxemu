add_library(nxemu_core STATIC
    modules/audio_module.cpp
    modules/cpu_module.cpp
    modules/input_module.cpp
    modules/loader_module.cpp
    modules/module_base.cpp
    modules/module_notification.cpp
    modules/module_settings.cpp
    modules/operating_system_module.cpp
    modules/system_modules.cpp
    modules/video_module.cpp
    settings/accuracy_settings.cpp
    settings/core_settings.cpp
    settings/settings.cpp
    i18n/plural_rule.cpp
    i18n/translation.cpp
    logging/backend.cpp
    logging/backend.h
    logging/filter.cpp
    logging/filter.h
    logging/log_entry.h
    logging/text_formatter.cpp
    logging/text_formatter.h
    app_init.cpp
    asserts.cpp
    crash_dump.cpp
    host_counter.cpp
    logging.cpp
    notification.cpp
    play_time.cpp
)

target_include_directories(nxemu_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/..
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(nxemu_core PRIVATE common yuzu_common)