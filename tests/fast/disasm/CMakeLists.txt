add_executable(test_a64_disassembler a64_disassembler.cpp
    "${NXEMU_FAST_TEST_SOURCE_DIR}/nxemu-cpu/disasm/Arm64Instruction.cpp"
    "${NXEMU_FAST_TEST_SOURCE_DIR}/nxemu-cpu/disasm/arm64_reg_name.cpp"
    "${NXEMU_FAST_TEST_SOURCE_DIR}/common/std_string.cpp"
    "${NXEMU_FAST_TEST_SOURCE_DIR}/common/platform.cpp")
target_include_directories(test_a64_disassembler BEFORE PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs" "${NXEMU_FAST_TEST_SOURCE_DIR}")
nxemu_fast_test(test_a64_disassembler)
