add_library(nxemu_core STATIC
    modules/cpu_module.cpp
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
    app_init.cpp
    logging.cpp
    notification.cpp
    play_time.cpp
    nxdb/nxdb_client.cpp
    nxdb/nxdb_database.cpp
    nxdb/nxdb_7z.cpp
    nxdb/nxdb_http.cpp
    nxdb/nxdb_zip.cpp
    ../3rd_party/monocypher/monocypher.c
    ../3rd_party/monocypher/monocypher-ed25519.c
)

target_include_directories(nxemu_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/..
    ${CMAKE_CURRENT_SOURCE_DIR}
)

if(NOT TARGET ZLIB::ZLIB)
    find_package(ZLIB REQUIRED)
endif()
target_link_libraries(nxemu_core PRIVATE common yuzu_common ZLIB::ZLIB lzma_7z)
if(WIN32)
    target_link_libraries(nxemu_core PRIVATE winhttp)
elseif(NOT ANDROID)
    target_link_libraries(nxemu_core PRIVATE ${CMAKE_DL_LIBS})
endif()