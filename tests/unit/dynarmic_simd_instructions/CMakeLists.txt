# Saturating SIMD instructions, FRINT on halves, CNTVCT_EL0 and fixed-point conversion.
if(ARCHITECTURE_x86_64 OR ARCHITECTURE_arm64)
    add_executable(test_dynarmic_simd_instructions jit.cpp $<TARGET_OBJECTS:nxemu-cpu>)
    target_include_directories(test_dynarmic_simd_instructions PRIVATE
        "${CMAKE_SOURCE_DIR}/src/nxemu-cpu")
    target_link_libraries(test_dynarmic_simd_instructions PRIVATE common yuzu_common
        yuzu_module_setup fmt merry::mcl)
    if(ARCHITECTURE_x86_64)
        target_link_libraries(test_dynarmic_simd_instructions PRIVATE ${_cpu_x64_libs})
    endif()
    nxemu_unit_test(test_dynarmic_simd_instructions LINUX)
endif()
