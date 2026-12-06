# MSVC profile guided optimization (PGO) of the Release modules.
#
# NXEMU_PGO=GENERATE  links instrumented modules and an empty <module>.pgd in
#                     NXEMU_PGO_DIR. Play games with src/script/pgo_train.ps1:
#                     it merges the counters into these .pgd files.
# NXEMU_PGO=USE       links the modules optimized with the .pgd files found in
#                     NXEMU_PGO_DIR.
#
# The same build directory can go from GENERATE to USE: only the modules are
# linked again. Linking GENERATE again resets the .pgd files, so keep a copy of
# a trained profile. Only modules passed to nxemu_enable_pgo() are affected.
set(NXEMU_PGO "OFF" CACHE STRING "MSVC profile guided optimization of Release modules: OFF, GENERATE or USE")
set_property(CACHE NXEMU_PGO PROPERTY STRINGS OFF GENERATE USE)
string(TOUPPER "${NXEMU_PGO}" NXEMU_PGO)
if(NOT NXEMU_PGO MATCHES "^(OFF|GENERATE|USE)$")
    message(FATAL_ERROR "NXEMU_PGO must be OFF, GENERATE or USE")
endif()
set(NXEMU_PGO_DIR "${CMAKE_BINARY_DIR}/pgo" CACHE PATH "Folder of the PGO profiles (<module>.pgd)")

if(NOT NXEMU_PGO STREQUAL "OFF")
    if(NOT MSVC OR CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(FATAL_ERROR "NXEMU_PGO is only supported with the MSVC compiler")
    endif()
    if(CMAKE_CONFIGURATION_TYPES AND NOT "Release" IN_LIST CMAKE_CONFIGURATION_TYPES)
        message(FATAL_ERROR "NXEMU_PGO only applies to the Release configuration")
    endif()
    get_filename_component(NXEMU_PGO_DIR "${NXEMU_PGO_DIR}" ABSOLUTE BASE_DIR "${CMAKE_BINARY_DIR}")
    file(MAKE_DIRECTORY "${NXEMU_PGO_DIR}")
    message(STATUS "PGO: ${NXEMU_PGO} in Release, profiles in ${NXEMU_PGO_DIR}")
endif()

# nxemu_enable_pgo(<module> [<static library>...])
# Compiles the module and the listed static libraries with /GL, so that the
# module link instruments (GENERATE) or optimizes (USE) all of their code.
# Code from other static libraries is linked as usual, without a profile.
function(nxemu_enable_pgo target)
    if(NXEMU_PGO STREQUAL "OFF")
        return()
    endif()
    foreach(_target ${target} ${ARGN})
        if(NOT TARGET ${_target})
            message(FATAL_ERROR "nxemu_enable_pgo: unknown target ${_target}")
        endif()
        # /GL on the compile, /LTCG on the library and module links.
        set_property(TARGET ${_target} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
    endforeach()
    set(_pgd "${NXEMU_PGO_DIR}/${target}.pgd")
    if(NXEMU_PGO STREQUAL "GENERATE")
        target_link_options(${target} PRIVATE "$<$<CONFIG:Release>:/GENPROFILE:PGD=${_pgd}>")
    else()
        if(NOT EXISTS "${_pgd}")
            message(FATAL_ERROR "NXEMU_PGO=USE: no profile for ${target} at ${_pgd}")
        endif()
        target_link_options(${target} PRIVATE "$<$<CONFIG:Release>:/USEPROFILE:PGD=${_pgd}>")
        # Link again when the profile changes.
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${_pgd}")
    endif()
endfunction()
