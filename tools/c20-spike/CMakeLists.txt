# Standalone AOT differential fuzzer, benchmark harness, and unit test suite.
# Shares the exact production compiler sources in src/nxemu-cpu/aot/ (single source of truth).
#   cmake -S tools/c20-spike -B build-c20 -G Ninja -DCMAKE_BUILD_TYPE=Release [-DC20_EXTERNAL=<checkout>/external]
#   cmake --build build-c20
cmake_minimum_required(VERSION 3.20)
project(c20-spike LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(REPO_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(C20_EXTERNAL ${REPO_ROOT}/external CACHE PATH "Folder with the mcl, fmt, boost, robin-map, xbyak and zstd submodules")

set(DYN ${REPO_ROOT}/src/nxemu-cpu/dynarmic)
file(GLOB_RECURSE DYN_SRCS ${DYN}/*.cpp)
list(FILTER DYN_SRCS EXCLUDE REGEX "/backend/arm64/|exception_handler_|x64_disassemble|llvm_disassemble|spin_lock_arm64|/disassembler/")
if (WIN32)
    list(APPEND DYN_SRCS ${DYN}/backend/x64/exception_handler_windows.cpp)
else()
    list(APPEND DYN_SRCS ${DYN}/backend/exception_handler_posix.cpp)
endif()

# The x64 block log prints guest code with the CPU module's A64 disassembler
list(APPEND DYN_SRCS
    ${REPO_ROOT}/src/nxemu-cpu/disasm/Arm64Instruction.cpp
    ${REPO_ROOT}/src/nxemu-cpu/disasm/arm64_reg_name.cpp
    ${REPO_ROOT}/src/common/platform.cpp
    ${REPO_ROOT}/src/common/std_string.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/log_stubs.cpp)
add_library(c20-dynarmic STATIC ${DYN_SRCS} ${C20_EXTERNAL}/mcl/src/assert.cpp ${C20_EXTERNAL}/fmt/src/format.cc)
target_include_directories(c20-dynarmic PUBLIC
    ${REPO_ROOT}/src
    ${REPO_ROOT}/src/nxemu-cpu
    ${C20_EXTERNAL}/boost
    ${C20_EXTERNAL}/mcl/include
    ${C20_EXTERNAL}/fmt/include
    ${C20_EXTERNAL}/robin-map/include
    ${C20_EXTERNAL}/xbyak)
target_compile_definitions(c20-dynarmic PUBLIC $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:ARCHITECTURE_x86_64=1> DYNARMIC_ENABLE_CPU_FEATURE_DETECTION=1 MCL_IGNORE_ASSERTS=1 FMT_USE_USER_DEFINED_LITERALS=1 BOOST_ALL_NO_LIB)
if (MSVC)
    target_compile_definitions(c20-dynarmic PUBLIC NOMINMAX _WIN32_WINNT=0x0A00 WINVER=0x0A00 _HAS_DEPRECATED_RESULT_OF)
    target_compile_options(c20-dynarmic PUBLIC /bigobj /utf-8 /Zc:__cplusplus /permissive- /W1)
endif()

file(GLOB ZSTD_SRCS
    ${C20_EXTERNAL}/zstd/lib/common/*.c
    ${C20_EXTERNAL}/zstd/lib/compress/*.c
    ${C20_EXTERNAL}/zstd/lib/decompress/*.c)
add_library(c20-zstd STATIC ${ZSTD_SRCS})
target_include_directories(c20-zstd PUBLIC ${C20_EXTERNAL}/zstd/lib ${C20_EXTERNAL}/zstd/lib/common)
target_compile_definitions(c20-zstd PRIVATE ZSTD_DISABLE_ASM=1)

set(AOT_DIR ${REPO_ROOT}/src/nxemu-cpu/aot)
add_library(c20-aot STATIC
    ${AOT_DIR}/aot_cache_store.cpp
    ${AOT_DIR}/aot_recipe.cpp
    ${AOT_DIR}/aot_profiler.cpp
    ${AOT_DIR}/aot_runtime.cpp
    ${AOT_DIR}/aot_compiler.cpp
    ${AOT_DIR}/aot_func_ir.cpp
    ${AOT_DIR}/aot_ssa_opt.cpp
    ${AOT_DIR}/aot_x64_pins.cpp
    ${AOT_DIR}/aot_x64_prepare.cpp
    ${AOT_DIR}/aot_x64_lower.cpp
    ${AOT_DIR}/aot_op_helpers.cpp
    ${AOT_DIR}/aot_x64_backend.cpp)
target_include_directories(c20-aot PUBLIC ${REPO_ROOT}/src)
target_compile_definitions(c20-aot PRIVATE NXEMU_AOT_HAS_ZSTD=1 NXEMU_AOT_CHECK_INVARIANTS=1)
target_link_libraries(c20-aot PUBLIC c20-dynarmic c20-zstd)

add_executable(c20-spike
    src/main.cpp
    src/massive_fuzz.cpp
    src/harness.cpp
    src/code_arena.cpp
    src/own_backend_adapter.cpp
    src/stubs.cpp)
target_link_libraries(c20-spike PRIVATE c20-aot)
target_compile_definitions(c20-spike PRIVATE C20_PRODUCTION_COMPILER=1)
if (MSVC)
    target_compile_options(c20-spike PRIVATE /Zi)
    target_link_options(c20-spike PRIVATE /DEBUG /OPT:REF /OPT:ICF)
    target_link_libraries(c20-spike PRIVATE dbghelp)
endif()

include(CTest)
if (BUILD_TESTING)
    add_executable(aot_ldp_test src/aot_ldp_test.cpp src/harness.cpp src/stubs.cpp)
    target_link_libraries(aot_ldp_test PRIVATE c20-aot)
    add_test(NAME aot_ldp_test COMMAND aot_ldp_test)

    foreach(test IN ITEMS aot_cache_test aot_runtime_test aot_e2e_test)
        add_executable(${test} ${AOT_DIR}/${test}.cpp src/stubs.cpp)
        target_link_libraries(${test} PRIVATE c20-aot)
        target_compile_options(${test} PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG> $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
        add_test(NAME ${test} COMMAND ${test})
    endforeach()
endif()
