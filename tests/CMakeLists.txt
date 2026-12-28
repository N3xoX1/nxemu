# Unit tests check portable logic. Platform tests execute native code on the host, an Apple
# silicon Mac: the macOS CI job runs them too, and ctest -L platform runs them locally.

# MSBuild compiles with /Zc:inline (RemoveUnreferencedCodeData), CMake's Ninja rules do not.
# Compile the tests the same way with both generators, so that a Ninja build also reports
# duplicate definitions that only an object without unreferenced inline functions exposes.
if(MSVC)
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:/Zc:inline>)
endif()

# Logging and assertion definitions for tests that link single production sources.
# Tests use the compiled fmt library, as the production libraries do: never define
# FMT_HEADER_ONLY in a test. An executable that mixes both has two definitions of fmt's
# functions, which MSVC rejects (LNK2005) as soon as a library needs a function that the
# header-only objects did not emit.
add_library(nxemu_test_support OBJECT common/support_stubs.cpp common/assert_stubs.cpp)
target_include_directories(nxemu_test_support PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(nxemu_test_support PUBLIC fmt::fmt)

add_subdirectory(unit)

option(NXEMU_BUILD_FAST_TESTS "Include the standalone suite in the full test build" ON)
if(NXEMU_BUILD_FAST_TESTS)
    add_subdirectory(fast)
    add_dependencies(nxemu_unit_tests nxemu_fast_tests)
endif()

include(CMakeDependentOption)
cmake_dependent_option(NXEMU_BUILD_PLATFORM_TESTS "Build the native code execution tests" ON
    "APPLE;ARCHITECTURE_arm64" OFF)
if(NXEMU_BUILD_PLATFORM_TESTS)
    add_subdirectory(platform)
endif()

# Linux and macOS linkers accept the duplicates of a header-only fmt: check for it here, so
# every CI job stops a test that defines FMT_HEADER_ONLY, not only a Windows one.
function(_nxemu_reject_header_only_fmt directory)
    get_property(_definitions DIRECTORY "${directory}" PROPERTY COMPILE_DEFINITIONS)
    if(_definitions MATCHES "FMT_HEADER_ONLY")
        message(FATAL_ERROR "${directory} defines FMT_HEADER_ONLY: tests link fmt::fmt (tests/CMakeLists.txt)")
    endif()
    get_property(_targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_target IN LISTS _targets)
        foreach(_property COMPILE_DEFINITIONS INTERFACE_COMPILE_DEFINITIONS)
            get_target_property(_definitions ${_target} ${_property})
            if(_definitions MATCHES "FMT_HEADER_ONLY")
                message(FATAL_ERROR "${_target} defines FMT_HEADER_ONLY: tests link fmt::fmt (tests/CMakeLists.txt)")
            endif()
        endforeach()
    endforeach()
    get_property(_subdirectories DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
    foreach(_subdirectory IN LISTS _subdirectories)
        _nxemu_reject_header_only_fmt("${_subdirectory}")
    endforeach()
endfunction()
_nxemu_reject_header_only_fmt("${CMAKE_CURRENT_SOURCE_DIR}")
