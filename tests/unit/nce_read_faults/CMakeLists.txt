# What a guest read fault does on Linux and Android, copied unchanged, over a fake memory and GPU.
set(_read_fault_inc "${CMAKE_CURRENT_BINARY_DIR}/read_fault.inc")
add_custom_command(OUTPUT "${_read_fault_inc}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/extract.py"
        "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/memory.cpp" "${_read_fault_inc}"
    DEPENDS extract.py "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/memory.cpp"
    VERBATIM)
add_executable(test_nce_read_faults nce_read_faults.cpp "${_read_fault_inc}")
target_include_directories(test_nce_read_faults PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_features(test_nce_read_faults PRIVATE cxx_std_20)
nxemu_unit_test(test_nce_read_faults LINUX)
