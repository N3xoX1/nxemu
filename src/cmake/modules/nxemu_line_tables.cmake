# Line tables turn the module and offset of a crash report into a source line. They do not change
# the generated code. src/script/package_symbols.sh takes them out of the shipped files.
option(NXEMU_LINE_TABLES "Add line tables to the optimised builds (Linux, macOS)" OFF)

# Applies to the directories added after the call.
function(nxemu_enable_line_tables)
    if(NOT NXEMU_LINE_TABLES OR MSVC)
        return()
    endif()
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        set(_flag -gline-tables-only)
    else()
        set(_flag -g1)
    endif()
    add_compile_options("$<$<AND:$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>,$<CONFIG:Release,MinSizeRel>>:${_flag}>")
endfunction()

# macOS leaves the line tables in the object files, and the linker deletes those that LTO makes.
# Keep them for dsymutil, for the shipped files only: they are large.
function(nxemu_keep_lto_objects)
    if(NOT NXEMU_LINE_TABLES OR NOT APPLE OR NOT NXEMU_ENABLE_LTO)
        return()
    endif()
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/lto-objects")
    foreach(_target IN LISTS ARGN)
        target_link_options(${_target} PRIVATE
            "$<$<CONFIG:Release,MinSizeRel>:LINKER:-object_path_lto,${CMAKE_BINARY_DIR}/lto-objects/${_target}.o>")
    endforeach()
endfunction()
