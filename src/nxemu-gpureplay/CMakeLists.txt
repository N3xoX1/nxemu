# GPU capture replayer (docs/gpu-capture.md). Windows only for now: it opens a Win32 window.
add_executable(nxgpureplay
    main.cpp
    stub_modules.h
)

target_include_directories(nxgpureplay PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/nxemu-core
    ${CMAKE_SOURCE_DIR}/src/nxemu-module-spec
    ${CMAKE_SOURCE_DIR}/src/common
    ${CMAKE_SOURCE_DIR}/src/yuzu_common
)

target_link_libraries(nxgpureplay PRIVATE
    common
    yuzu_common
    nxemu_core
    fmt::fmt
    zstd::zstd
    ${CMAKE_DL_LIBS}
)
nxemu_set_app_output(nxgpureplay)
add_dependencies(nxgpureplay nxemu-video)
