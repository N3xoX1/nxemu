add_library(common STATIC
    base64.cpp
    dynamic_library.cpp
    error.cpp
    file.cpp
    json.cpp
    json_util.cpp
    path.cpp
    path_finder.cpp
    platform.cpp
    sha256.cpp
    shell_open.cpp
    spin_lock.cpp
    stb.cpp
    std_string.cpp
    virtual_buffer.cpp
)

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

target_link_libraries(common PUBLIC stb::headers)
target_link_libraries(common PRIVATE ${CMAKE_DL_LIBS})
