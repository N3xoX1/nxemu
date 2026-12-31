add_library(common STATIC
    base64.cpp
    cityhash.cpp
    dynamic_library.cpp
    error.cpp
    file.cpp
    hex_util.cpp
    json.cpp
    json_util.cpp
    path.cpp
    path_finder.cpp
    platform.cpp
    process_barrier.cpp
    sha256.cpp
    shell_open.cpp
    spin_lock.cpp
    state_archive.cpp
    state_file.cpp
    stb.cpp
    std_string.cpp
    steady_clock.cpp
    system_memory.cpp
    thread.cpp
    uuid.cpp
    virtual_buffer.cpp
    zstd_compression.cpp
)

if(ARCHITECTURE_x86_64)
    target_sources(common PRIVATE
        x64/cpu_detect.cpp
        x64/rdtsc.cpp
    )
endif()

target_include_directories(common PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/..
    ${CMAKE_CURRENT_SOURCE_DIR}
)

if(NOT MSVC)
    set_source_files_properties(stb.cpp PROPERTIES COMPILE_OPTIONS "-Wno-implicit-fallthrough;-Wno-missing-declarations;-Wno-missing-field-initializers")
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    # alignment.h calls sized operator delete, so its users need Clang's opt-in too, especially with libstdc++.
    target_compile_options(common PUBLIC "$<$<COMPILE_LANGUAGE:CXX>:-fsized-deallocation>")
endif()

target_link_libraries(common PUBLIC stb::headers Boost::headers fmt::fmt Threads::Threads)
target_link_libraries(common PRIVATE zstd::zstd ${CMAKE_DL_LIBS})

nxemu_check_format(common)
