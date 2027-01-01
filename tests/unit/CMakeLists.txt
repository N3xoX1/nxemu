add_custom_target(nxemu_unit_tests)
add_custom_target(nxemu_linux_unit_tests)

function(nxemu_unit_test name)
    add_dependencies(nxemu_unit_tests ${name})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES LABELS unit TIMEOUT 120)
    if("LINUX" IN_LIST ARGN)
        add_dependencies(nxemu_linux_unit_tests ${name})
        set_property(TEST ${name} APPEND PROPERTY LABELS linux_ci)
    endif()
endfunction()

add_executable(test_gpu_accuracy gpu_accuracy.cpp)
target_include_directories(test_gpu_accuracy PRIVATE "${CMAKE_SOURCE_DIR}/src")
nxemu_unit_test(test_gpu_accuracy LINUX)

add_executable(test_gpu_sync_level gpu_sync_level.cpp)
target_include_directories(test_gpu_sync_level PRIVATE "${CMAKE_SOURCE_DIR}/src")
nxemu_unit_test(test_gpu_sync_level LINUX)

add_executable(test_loading_detector loading_detector.cpp)
target_include_directories(test_loading_detector PRIVATE "${CMAKE_SOURCE_DIR}/src")
nxemu_unit_test(test_loading_detector LINUX)

add_executable(test_coherence_lifetime coherence/coherence_lifetime_test.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/lifetime/resource_lifetime.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/coherence/manager.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/coherence/physical_dependencies.cpp")
target_include_directories(test_coherence_lifetime PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost")
target_compile_definitions(test_coherence_lifetime PRIVATE NXEMU_DEPENDENCY_TRACKER=1)
target_link_libraries(test_coherence_lifetime PRIVATE nxemu_test_support yuzu_common fmt::fmt Threads::Threads)
nxemu_unit_test(test_coherence_lifetime LINUX)

add_executable(test_physical_dependencies coherence/physical_dependencies_test.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/lifetime/resource_lifetime.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/coherence/manager.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/coherence/physical_dependencies.cpp")
target_include_directories(test_physical_dependencies PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost")
target_compile_definitions(test_physical_dependencies PRIVATE NXEMU_DEPENDENCY_TRACKER=1)
target_link_libraries(test_physical_dependencies PRIVATE nxemu_test_support yuzu_common fmt::fmt Threads::Threads)
nxemu_unit_test(test_physical_dependencies LINUX)

add_executable(test_gpu_ir gpu_ir/gpu_ir.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/coherence/physical_dependencies.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/ir/graphics_state.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/ir/maxwell_frontend.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/ir/maxwell_lowering.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/ir/state_changes.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/surface.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/transform_feedback.cpp")
target_include_directories(test_gpu_ir PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-video" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/boost")
target_link_libraries(test_gpu_ir PRIVATE nxemu_test_support Threads::Threads)
nxemu_unit_test(test_gpu_ir LINUX)

# A frontend that is not Maxwell over the same GPU IR
add_executable(test_gpu_frontend gpu_frontend/api_frontend.cpp)
target_include_directories(test_gpu_frontend PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-video" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/boost")
add_dependencies(test_gpu_frontend video_core yuzu_common common)
target_link_libraries(test_gpu_frontend PRIVATE nxemu_test_support
    $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common>
    fmt bc_decoder stb_dxt)
nxemu_unit_test(test_gpu_frontend)

# Bindings of a draw: signals, write journal, Compare and an invalidation fuzzer.
add_executable(test_draw_bindings draw_bindings/bindings.cpp)
target_include_directories(test_draw_bindings PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_draw_bindings PRIVATE nxemu_test_support)
nxemu_unit_test(test_draw_bindings LINUX)

# Slots of the bindless global set: allocator, deferred recycling, fallback and a recycling fuzzer.
add_executable(test_bindless_slots draw_bindings/bindless_slots.cpp)
target_include_directories(test_bindless_slots PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_bindless_slots PRIVATE nxemu_test_support)
nxemu_unit_test(test_bindless_slots LINUX)

add_executable(test_lazy_page_tables memory_reclaim/lazy_page_tables.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/multi_level_page_table.cpp")
target_link_libraries(test_lazy_page_tables PRIVATE nxemu_test_support yuzu_common common)
if(NOT MSVC)
    target_compile_options(test_lazy_page_tables PRIVATE
        -O1 -fsanitize=address -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(test_lazy_page_tables PRIVATE -fsanitize=address)
endif()
nxemu_unit_test(test_lazy_page_tables LINUX)

add_executable(test_memory_reclaim memory_reclaim/reclaim.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/hle/kernel/k_page_heap.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/host_memory.cpp")
target_include_directories(test_memory_reclaim PRIVATE "${CMAKE_SOURCE_DIR}/src/nxemu-os")
target_link_libraries(test_memory_reclaim PRIVATE nxemu_test_support yuzu_common common)
if(APPLE)
    target_sources(test_memory_reclaim PRIVATE "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/nce_direct_map.cpp")
endif()
nxemu_unit_test(test_memory_reclaim LINUX)

add_executable(test_lot1_audio eden_lot1/audio.cpp)
target_include_directories(test_lot1_audio PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_lot1_audio PRIVATE fmt::fmt)
nxemu_unit_test(test_lot1_audio LINUX)

add_executable(test_audio_compressor audio_compressor/compressor.cpp)
target_include_directories(test_audio_compressor PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_audio_compressor PRIVATE fmt::fmt)
nxemu_unit_test(test_audio_compressor LINUX)

add_executable(test_audio_limiter audio_limiter/limiter.cpp)
target_include_directories(test_audio_limiter PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_audio_limiter PRIVATE fmt::fmt)
nxemu_unit_test(test_audio_limiter LINUX)

# The SIMD versions of the audio commands against plain code.
add_executable(test_audio_kernels audio_kernels/kernels.cpp)
target_include_directories(test_audio_kernels PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_audio_kernels PRIVATE nxemu_test_support common)
nxemu_unit_test(test_audio_kernels LINUX)

# Audio callbacks must not outlive their manager; circular sinks own no upsampler.
add_executable(test_audio_manager_lifetime audio_lifetime/manager.cpp
    ${CMAKE_SOURCE_DIR}/src/nxemu-os/core/audio/audio_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/nxemu-os/core/audio/audio_event.cpp)
add_executable(test_circular_sink_cleanup audio_lifetime/circular_sink.cpp)
foreach(_test test_audio_manager_lifetime test_circular_sink_cleanup)
    target_include_directories(${_test} PRIVATE "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/src/nxemu-os" "${CMAKE_SOURCE_DIR}/external/boost"
        "${CMAKE_SOURCE_DIR}/external/fmt/include")
    target_link_libraries(${_test} PRIVATE nxemu_test_support)
    if(NOT MSVC)
        target_compile_options(${_test} PRIVATE
            -O1 -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${_test} PRIVATE -fsanitize=address,undefined)
    endif()
    nxemu_unit_test(${_test})
endforeach()

# Which session the audio renderer waits for.
file(GLOB_RECURSE _audio_commands CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/nxemu-audio/renderer/*.cpp")
add_executable(test_audio_render_pacing audio_render_pacing/pacing.cpp ${_audio_commands}
    "${CMAKE_SOURCE_DIR}/src/nxemu-audio/adsp/apps/audio_renderer/audio_renderer.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-audio/adsp/apps/audio_renderer/command_list_processor.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-audio/sink/sink_stream.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-audio/sink/speaker_layout.cpp")
target_include_directories(test_audio_render_pacing PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/boost" "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_audio_render_pacing PRIVATE nxemu_test_support common yuzu_common fmt::fmt
    Threads::Threads)
nxemu_unit_test(test_audio_render_pacing)

# Guest audio renderer parameters: bounds, resample ratio and filter, guest layouts.
add_executable(test_audio_renderer_bounds audio_renderer_bounds/bounds.cpp)
target_include_directories(test_audio_renderer_bounds PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_audio_renderer_bounds PRIVATE nxemu_test_support common)
if(NOT MSVC)
    target_compile_options(test_audio_renderer_bounds PRIVATE
        -O1 -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(test_audio_renderer_bounds PRIVATE -fsanitize=address,undefined)
endif()
nxemu_unit_test(test_audio_renderer_bounds LINUX)

add_executable(test_lot1_lifecycle eden_lot1/lifecycle.cpp
    "${CMAKE_SOURCE_DIR}/src/common/state_archive.cpp")
target_include_directories(test_lot1_lifecycle PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_lot1_lifecycle PRIVATE nxemu_test_support fmt::fmt)
nxemu_unit_test(test_lot1_lifecycle LINUX)

if(ARCHITECTURE_x86_64)
    add_executable(test_lot1_tsc eden_lot1/tsc.cpp
        "${CMAKE_SOURCE_DIR}/src/common/x64/rdtsc.cpp"
        "${CMAKE_SOURCE_DIR}/src/common/steady_clock.cpp")
    target_include_directories(test_lot1_tsc PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_link_libraries(test_lot1_tsc PRIVATE Threads::Threads)
    nxemu_unit_test(test_lot1_tsc LINUX)
endif()

if(ARCHITECTURE_x86_64)
    set(_cpu_x64_libs Zydis)
    if(TARGET zstd::zstd)
        list(APPEND _cpu_x64_libs zstd::zstd)
    endif()
    add_executable(test_dynarmic_ties_away dynarmic_ties_away/jit.cpp
        $<TARGET_OBJECTS:nxemu-cpu>)
    target_include_directories(test_dynarmic_ties_away PRIVATE "${CMAKE_SOURCE_DIR}/src/nxemu-cpu")
    target_link_libraries(test_dynarmic_ties_away PRIVATE common yuzu_common module_common fmt merry::mcl ${_cpu_x64_libs})
    nxemu_unit_test(test_dynarmic_ties_away LINUX)

    # FP compares raise exceptions only where A64 does (skipped FCCMP, FCMPE on a quiet NaN).
    add_executable(test_dynarmic_fp_exceptions dynarmic_fp_exceptions/jit.cpp
        $<TARGET_OBJECTS:nxemu-cpu>)
    target_include_directories(test_dynarmic_fp_exceptions PRIVATE "${CMAKE_SOURCE_DIR}/src/nxemu-cpu")
    target_link_libraries(test_dynarmic_fp_exceptions PRIVATE common yuzu_common module_common fmt merry::mcl ${_cpu_x64_libs})
    nxemu_unit_test(test_dynarmic_fp_exceptions LINUX)

    # The constant pool empties with the cache instead of filling up over a session.
    add_executable(test_dynarmic_constant_pool dynarmic_constant_pool/jit.cpp
        $<TARGET_OBJECTS:nxemu-cpu>)
    target_include_directories(test_dynarmic_constant_pool PRIVATE "${CMAKE_SOURCE_DIR}/src/nxemu-cpu")
    target_link_libraries(test_dynarmic_constant_pool PRIVATE common yuzu_common module_common fmt merry::mcl ${_cpu_x64_libs})
    nxemu_unit_test(test_dynarmic_constant_pool LINUX)

    foreach(_aot_test aot_cache aot_runtime aot_e2e)
        add_executable(test_${_aot_test} "${CMAKE_SOURCE_DIR}/src/nxemu-cpu/aot/${_aot_test}_test.cpp"
            $<TARGET_OBJECTS:nxemu-cpu>)
        target_include_directories(test_${_aot_test} PRIVATE
            "${CMAKE_SOURCE_DIR}/src"
            "${CMAKE_SOURCE_DIR}/src/nxemu-cpu"
            "${CMAKE_SOURCE_DIR}/external/boost"
            "${CMAKE_SOURCE_DIR}/external/mcl/include"
            "${CMAKE_SOURCE_DIR}/external/fmt/include"
            "${CMAKE_SOURCE_DIR}/external/robin-map/include"
            "${CMAKE_SOURCE_DIR}/external/xbyak")
        target_compile_options(test_${_aot_test} PRIVATE
            $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG> $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
        target_link_libraries(test_${_aot_test} PRIVATE common yuzu_common module_common fmt merry::mcl ${_cpu_x64_libs})
        nxemu_unit_test(test_${_aot_test} LINUX)
    endforeach()
endif()

if(ARCHITECTURE_x86_64 OR ARCHITECTURE_arm64)
    # Exercise the JIT objects shipped in the CPU module, including its Release flags.
    add_executable(test_dynarmic_regalloc dynarmic_regalloc/jit.cpp
        $<TARGET_OBJECTS:nxemu-cpu>)
    target_include_directories(test_dynarmic_regalloc PRIVATE "${CMAKE_SOURCE_DIR}/src/nxemu-cpu")
    target_link_libraries(test_dynarmic_regalloc PRIVATE common yuzu_common module_common fmt merry::mcl ${_cpu_x64_libs})
    nxemu_unit_test(test_dynarmic_regalloc LINUX)

    add_executable(test_dynarmic_side_exits dynarmic_side_exits/jit.cpp
        $<TARGET_OBJECTS:nxemu-cpu>)
    target_include_directories(test_dynarmic_side_exits PRIVATE "${CMAKE_SOURCE_DIR}/src/nxemu-cpu")
    target_link_libraries(test_dynarmic_side_exits PRIVATE common yuzu_common module_common fmt merry::mcl)
    if(ARCHITECTURE_x86_64)
        target_link_libraries(test_dynarmic_side_exits PRIVATE ${_cpu_x64_libs})
    endif()
    nxemu_unit_test(test_dynarmic_side_exits LINUX)

    # Vector arithmetic, min/max and compares: NaNs, signed zeros, denormals and the invalid flag.
    add_executable(test_dynarmic_vector_fp dynarmic_vector_fp/jit.cpp
        $<TARGET_OBJECTS:nxemu-cpu>)
    target_include_directories(test_dynarmic_vector_fp PRIVATE "${CMAKE_SOURCE_DIR}/src/nxemu-cpu")
    target_link_libraries(test_dynarmic_vector_fp PRIVATE common yuzu_common module_common fmt merry::mcl)
    if(ARCHITECTURE_x86_64)
        target_link_libraries(test_dynarmic_vector_fp PRIVATE ${_cpu_x64_libs})
    endif()
    nxemu_unit_test(test_dynarmic_vector_fp LINUX)

    # Returns, vector pairs, barriers, masks, linked blocks and exclusives through the emitted code.
    add_executable(test_dynarmic_codegen dynarmic_codegen/jit.cpp
        $<TARGET_OBJECTS:nxemu-cpu>)
    target_include_directories(test_dynarmic_codegen PRIVATE "${CMAKE_SOURCE_DIR}/src/nxemu-cpu")
    target_link_libraries(test_dynarmic_codegen PRIVATE common yuzu_common module_common fmt merry::mcl
        Threads::Threads)
    if(ARCHITECTURE_x86_64)
        target_link_libraries(test_dynarmic_codegen PRIVATE ${_cpu_x64_libs})
    endif()
    nxemu_unit_test(test_dynarmic_codegen LINUX)

    # LSE atomics, LDAPR and pointer authentication against the Arm ARM.
    add_executable(test_dynarmic_armv8_instructions dynarmic_armv8_instructions/jit.cpp
        $<TARGET_OBJECTS:nxemu-cpu>)
    target_include_directories(test_dynarmic_armv8_instructions PRIVATE "${CMAKE_SOURCE_DIR}/src/nxemu-cpu")
    target_link_libraries(test_dynarmic_armv8_instructions PRIVATE common yuzu_common module_common fmt merry::mcl
        Threads::Threads)
    if(ARCHITECTURE_x86_64)
        target_link_libraries(test_dynarmic_armv8_instructions PRIVATE ${_cpu_x64_libs})
    endif()
    nxemu_unit_test(test_dynarmic_armv8_instructions LINUX)

    # Scalar saturation, half-precision scalars, 32-bit SHA1 and privileged system registers.
    add_executable(test_dynarmic_missing_instructions dynarmic_missing_instructions/jit.cpp
        $<TARGET_OBJECTS:nxemu-cpu>)
    target_include_directories(test_dynarmic_missing_instructions PRIVATE "${CMAKE_SOURCE_DIR}/src/nxemu-cpu")
    target_link_libraries(test_dynarmic_missing_instructions PRIVATE common yuzu_common module_common fmt merry::mcl)
    if(ARCHITECTURE_x86_64)
        target_link_libraries(test_dynarmic_missing_instructions PRIVATE ${_cpu_x64_libs})
    endif()
    nxemu_unit_test(test_dynarmic_missing_instructions LINUX)
endif()

# Real Fermi2D, software blitter, GPU page tables and device-memory mappings.
# The fixture models cache notifications; GPU cache integration needs a renderer.
add_executable(test_fast_copy fast_copy/fast_copy.cpp)
target_include_directories(test_fast_copy PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/boost")
add_dependencies(test_fast_copy video_core yuzu_common common)
target_link_libraries(test_fast_copy PRIVATE nxemu_test_support
    $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common>
    fmt bc_decoder stb_dxt)
nxemu_unit_test(test_fast_copy)

# The channel list under two threads, and which compute launches run.
add_executable(test_gpu_channels gpu_channels/gpu_channels.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_settings.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_enum_strings.cpp")
target_include_directories(test_gpu_channels PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/src/nxemu-video"
    "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost")
target_link_libraries(test_gpu_channels PRIVATE nxemu_test_support video_core)
nxemu_unit_test(test_gpu_channels)

# CPU ASTC decoder against texels computed with the ASTC specification formulas.
add_executable(test_astc_spec astc_spec/cpu.cpp)
target_include_directories(test_astc_spec PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost")
add_dependencies(test_astc_spec video_core yuzu_common common)
target_link_libraries(test_astc_spec PRIVATE nxemu_test_support
    $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common> fmt)
nxemu_unit_test(test_astc_spec)

option(NXEMU_BUILD_COPY_GPU_TESTS "Build the manual headless Vulkan copy integration test" OFF)
if(NXEMU_BUILD_COPY_GPU_TESTS)
    add_executable(test_strided_copy_gpu strided_handles/gpu_copy.cpp
        "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_settings.cpp"
        "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_enum_strings.cpp")
    target_include_directories(test_strided_copy_gpu PRIVATE "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/src/nxemu-video"
        "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost")
    target_link_libraries(test_strided_copy_gpu PRIVATE nxemu_test_support video_core
        Vulkan::Headers Vulkan::UtilityHeaders GPUOpen::VulkanMemoryAllocator ${CMAKE_DL_LIBS})
    add_executable(test_fast_copy_gpu fast_copy/gpu_copy.cpp
        "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_settings.cpp"
        "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_enum_strings.cpp")
    target_include_directories(test_fast_copy_gpu PRIVATE "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/src/nxemu-video"
        "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost")
    add_dependencies(test_fast_copy_gpu video_core yuzu_common common shader_recompiler sirit)
    target_link_libraries(test_fast_copy_gpu PRIVATE nxemu_test_support video_core
        Vulkan::Headers Vulkan::UtilityHeaders GPUOpen::VulkanMemoryAllocator ${CMAKE_DL_LIBS})
    # ASTC compute decoder: spec blocks, GPU/CPU fuzz and "bench" (decode time)
    find_package(Vulkan)
    if(Vulkan_FOUND)
        add_executable(test_astc_spec_gpu astc_spec/gpu.cpp)
        target_include_directories(test_astc_spec_gpu PRIVATE "${CMAKE_SOURCE_DIR}/src"
            "${CMAKE_BINARY_DIR}/src/yuzu_video_core/host_shaders/include"
            "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost")
        add_dependencies(test_astc_spec_gpu video_core yuzu_common common host_shaders)
        target_link_libraries(test_astc_spec_gpu PRIVATE nxemu_test_support Vulkan::Vulkan
            $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common> fmt)
    endif()
endif()

if(NOT MSVC)
    # Instrument the production paths themselves, not just the test executable.
    add_executable(test_fast_copy_sanitized fast_copy/fast_copy.cpp
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/coherence/physical_dependencies.cpp"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/engines/engine_upload.cpp"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/engines/fermi_2d.cpp"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/engines/maxwell_dma.cpp"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/engines/sw_blitter/blitter.cpp"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/textures/decoders.cpp"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/memory_manager.cpp"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/host1x/gpu_device_memory_manager.cpp")
    target_include_directories(test_fast_copy_sanitized PRIVATE "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/src/nxemu-video"
        "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost")
    add_dependencies(test_fast_copy_sanitized video_core yuzu_common common)
    target_link_libraries(test_fast_copy_sanitized PRIVATE nxemu_test_support
        $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common>
        fmt bc_decoder stb_dxt)
    target_compile_options(test_fast_copy_sanitized PRIVATE
        -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(test_fast_copy_sanitized PRIVATE -fsanitize=address,undefined)
    nxemu_unit_test(test_fast_copy_sanitized)
endif()

# Host1x method bounds, VP9 carries, software blitter formats and quad tables.
add_executable(test_engine_inputs engine_inputs/engines.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/cdma_pusher.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/engines/sw_blitter/converter.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_settings.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_enum_strings.cpp")
target_include_directories(test_engine_inputs PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/src/nxemu-video"
    "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost"
    $<TARGET_PROPERTY:video_core,INCLUDE_DIRECTORIES>)
target_link_libraries(test_engine_inputs PRIVATE nxemu_test_support video_core)
if(NOT MSVC)
    target_compile_options(test_engine_inputs PRIVATE
        -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(test_engine_inputs PRIVATE -fsanitize=address,undefined)
endif()
nxemu_unit_test(test_engine_inputs)

# Compile the production integer folding pass and IR with sanitizers as well as the test.
add_library(shader_test_ir STATIC)
foreach(source attribute basic_block condition flow_test ir_emitter microinstruction opcodes patch program type value)
    target_sources(shader_test_ir PRIVATE
        "${CMAKE_SOURCE_DIR}/src/yuzu_shader_recompiler/frontend/ir/${source}.cpp")
endforeach()
foreach(source constant_propagation_pass dead_code_elimination_pass identity_removal_pass ssa_cse_pass verification_pass)
    target_sources(shader_test_ir PRIVATE
        "${CMAKE_SOURCE_DIR}/src/yuzu_shader_recompiler/ir_opt/${source}.cpp")
endforeach()
target_include_directories(shader_test_ir PUBLIC "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/boost" "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(shader_test_ir PUBLIC nxemu_test_support)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(shader_test_ir PUBLIC -fbracket-depth=1024)
endif()
if(NOT MSVC)
    target_compile_options(shader_test_ir PUBLIC -O1 -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(shader_test_ir INTERFACE -fsanitize=address,undefined)
endif()

add_executable(test_shader_constant_folding shader_constant_folding/folding.cpp)
add_executable(test_shader_fuzz shader_fuzz/shader_fuzz.cpp)
foreach(target test_shader_constant_folding test_shader_fuzz)
    target_link_libraries(${target} PRIVATE shader_test_ir)
    nxemu_unit_test(${target} LINUX)
endforeach()

# Host thread state and Host1x syncpoint cancellation, under ASan and UBSan.
add_executable(test_session_lifecycle
    session_lifecycle/test_session_lifecycle.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/host1x/syncpoint_manager.cpp")
target_include_directories(test_session_lifecycle PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_session_lifecycle PRIVATE Threads::Threads)
target_compile_options(test_session_lifecycle PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG> $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
if(NOT MSVC)
    target_compile_options(test_session_lifecycle PRIVATE -O1 -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(test_session_lifecycle PRIVATE -fsanitize=address,undefined)
endif()
nxemu_unit_test(test_session_lifecycle)

# An avatar that is not an image, a time buffer without room and cache storages with an index.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(_avatar_generated "${CMAKE_CURRENT_BINARY_DIR}/guest_service_inputs")
add_custom_command(OUTPUT "${_avatar_generated}/avatar.inc"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${_avatar_generated}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/guest_service_inputs/extract.py"
        "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/hle/service/acc/acc.cpp" "${_avatar_generated}/avatar.inc"
    DEPENDS guest_service_inputs/extract.py "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/hle/service/acc/acc.cpp"
    VERBATIM)
set(_loader_files "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys")
add_executable(test_guest_service_inputs guest_service_inputs/inputs.cpp "${_avatar_generated}/avatar.inc"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/hle/service/psc/time/time_zone.cpp"
    "${CMAKE_SOURCE_DIR}/src/3rd_party/tz/tz.cpp" "${_loader_files}/savedata_factory.cpp"
    "${_loader_files}/save_backup.cpp" "${_loader_files}/save_file.cpp"
    "${_loader_files}/save_journal.cpp" "${_loader_files}/save_transaction.cpp"
    "${_loader_files}/vfs/vfs.cpp" "${_loader_files}/vfs/vfs_real.cpp"
    "${_loader_files}/vfs/vfs_types.cpp")
target_include_directories(test_guest_service_inputs PRIVATE "${_avatar_generated}"
    $<TARGET_PROPERTY:nxemu-os,INCLUDE_DIRECTORIES> "${CMAKE_SOURCE_DIR}/src/nxemu-loader")
target_link_libraries(test_guest_service_inputs PRIVATE nxemu_test_support yuzu_common common fmt::fmt
    minizip::minizip zstd::zstd Threads::Threads)
nxemu_unit_test(test_guest_service_inputs)

add_executable(test_parallel_unswizzle parallel_unswizzle/unswizzle.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/textures/decoders.cpp")
target_include_directories(test_parallel_unswizzle PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-video" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_parallel_unswizzle PRIVATE nxemu_test_support common fmt::fmt Threads::Threads)
nxemu_unit_test(test_parallel_unswizzle)

add_executable(test_block_linear_swizzle block_linear_swizzle/swizzle.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/textures/decoders.cpp")
target_include_directories(test_block_linear_swizzle PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-video" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_block_linear_swizzle PRIVATE nxemu_test_support common fmt::fmt Threads::Threads)
nxemu_unit_test(test_block_linear_swizzle)

add_executable(test_texture_fast_blocks texture_fast_blocks/blocks.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/textures/workers.cpp")
target_include_directories(test_texture_fast_blocks PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-video" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_texture_fast_blocks PRIVATE nxemu_test_support common yuzu_common stb::headers
    stb_dxt fmt::fmt Threads::Threads)
# Most random blocks are malformed: the plain decoder must give its error color, not stop
target_compile_definitions(test_texture_fast_blocks PRIVATE NDEBUG)
nxemu_unit_test(test_texture_fast_blocks)

add_executable(test_lock_both lock_both/lock_both.cpp)
target_include_directories(test_lock_both PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_lock_both PRIVATE common Threads::Threads)
nxemu_unit_test(test_lock_both)

add_executable(test_lock_order lock_order/lock_order.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/lock_order.cpp")
target_compile_definitions(test_lock_order PRIVATE NXEMU_CHECK_LOCK_ORDER=1)
target_include_directories(test_lock_order PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_lock_order PRIVATE common Threads::Threads)
nxemu_unit_test(test_lock_order LINUX)

add_executable(test_process_barrier process_barrier/process_barrier.cpp)
target_include_directories(test_process_barrier PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_process_barrier PRIVATE common Threads::Threads)
nxemu_unit_test(test_process_barrier LINUX)

add_executable(test_buffer_runtime buffer_runtime/buffer_runtime.cpp)
target_include_directories(test_buffer_runtime PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_buffer_runtime PRIVATE common)
nxemu_unit_test(test_buffer_runtime LINUX)

add_executable(test_memory_tracker memory_tracker/memory_tracker.cpp)
target_include_directories(test_memory_tracker PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_memory_tracker PRIVATE common)
nxemu_unit_test(test_memory_tracker LINUX)

add_executable(test_query_fences query_fences/fences.cpp frame_journal/disabled.cpp
    "${CMAKE_SOURCE_DIR}/src/common/spin_lock.cpp")
target_include_directories(test_query_fences BEFORE PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/query_fences/stubs" "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/boost" "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_query_fences PRIVATE nxemu_test_support fmt::fmt Threads::Threads)
target_compile_options(test_query_fences PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG> $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
nxemu_unit_test(test_query_fences)

add_executable(test_fence_profile query_fences/profile.cpp)
target_include_directories(test_fence_profile PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_fence_profile PRIVATE fmt::fmt)
nxemu_unit_test(test_fence_profile LINUX)

add_executable(test_display_pace display_pace/main.cpp)
target_include_directories(test_display_pace PRIVATE "${CMAKE_SOURCE_DIR}/src")
nxemu_unit_test(test_display_pace LINUX)

add_executable(test_early_frames display_pace/early_frames.cpp)
target_include_directories(test_early_frames PRIVATE "${CMAKE_SOURCE_DIR}/src")
nxemu_unit_test(test_early_frames LINUX)

add_executable(test_frame_lead frame_lead/main.cpp)
target_include_directories(test_frame_lead PRIVATE "${CMAKE_SOURCE_DIR}/src")
nxemu_unit_test(test_frame_lead LINUX)

add_executable(test_early_present early_present/main.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/hle/service/nvnflinger/hardware_composer.cpp")
target_include_directories(test_early_present BEFORE PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/early_present/stubs" "${CMAKE_SOURCE_DIR}/src/nxemu-os"
    "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/external/boost")
nxemu_unit_test(test_early_present LINUX)

add_executable(test_frame_journal frame_journal/main.cpp)
target_include_directories(test_frame_journal PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_frame_journal PRIVATE fmt::fmt)
nxemu_unit_test(test_frame_journal LINUX)

add_executable(test_transfer_profile query_fences/transfers.cpp)
target_include_directories(test_transfer_profile PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_transfer_profile PRIVATE fmt::fmt)
nxemu_unit_test(test_transfer_profile LINUX)

add_executable(test_query_pending_results query_fences/pending_results.cpp)
target_include_directories(test_query_pending_results PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_features(test_query_pending_results PRIVATE cxx_std_20)
nxemu_unit_test(test_query_pending_results LINUX)

add_executable(test_object_pool query_fences/object_pool.cpp
    "${CMAKE_SOURCE_DIR}/src/common/spin_lock.cpp")
target_include_directories(test_object_pool PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_features(test_object_pool PRIVATE cxx_std_20)
nxemu_unit_test(test_object_pool LINUX)

add_executable(test_pending_payloads query_fences/pending_payloads.cpp)
target_include_directories(test_pending_payloads PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_features(test_pending_payloads PRIVATE cxx_std_20)
nxemu_unit_test(test_pending_payloads LINUX)

# The production query cache: a CPU read next to a report the GPU thread is still protecting
add_executable(test_query_result_protection query_fences/result_protection.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_settings.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_enum_strings.cpp")
target_include_directories(test_query_result_protection PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/src/nxemu-video"
    "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost")
target_link_libraries(test_query_result_protection PRIVATE nxemu_test_support video_core
    Threads::Threads)
nxemu_unit_test(test_query_result_protection)

add_executable(test_startup_wait session_lifecycle/startup_wait.cpp)
target_include_directories(test_startup_wait PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_features(test_startup_wait PRIVATE cxx_std_20)
target_link_libraries(test_startup_wait PRIVATE Threads::Threads)
nxemu_unit_test(test_startup_wait)

# Game launch on the emulation thread: release, failed preparation, cancellation and shutdown.
add_executable(test_launch_gate session_lifecycle/launch_gate.cpp)
target_include_directories(test_launch_gate PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_features(test_launch_gate PRIVATE cxx_std_20)
target_link_libraries(test_launch_gate PRIVATE Threads::Threads)
if(NOT MSVC)
    target_compile_options(test_launch_gate PRIVATE -O1 -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(test_launch_gate PRIVATE -fsanitize=thread)
endif()
nxemu_unit_test(test_launch_gate)

# SPIR-V layout of constant buffers. Link the archives themselves: their dependencies would
# bring a second definition of the logging functions.
add_executable(test_spirv_constant_buffers spirv_constant_buffers/layout.cpp
    spirv_constant_buffers/runtime_fetch.cpp)
target_compile_options(test_spirv_constant_buffers PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG> $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
target_include_directories(test_spirv_constant_buffers PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/boost" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/sirit/include"
    "${CMAKE_SOURCE_DIR}/external/sirit/externals/SPIRV-Headers/include")
add_dependencies(test_spirv_constant_buffers shader_recompiler sirit fmt common)
target_link_libraries(test_spirv_constant_buffers PRIVATE nxemu_test_support
    $<TARGET_FILE:shader_recompiler> $<TARGET_FILE:sirit> $<TARGET_FILE:fmt> $<TARGET_FILE:common>)
target_compile_options(test_spirv_constant_buffers PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG> $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
nxemu_unit_test(test_spirv_constant_buffers)

# Application control metadata (NACP) parsing.
add_executable(test_loader_metadata loader_metadata/nacp.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/control_metadata.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs_vector.cpp")
target_include_directories(test_loader_metadata PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader" "${CMAKE_SOURCE_DIR}/external/fmt/include")
# The NACP reader inflates compressed titles. On Apple, external/ finds the SDK zlib, and
# that imported target is only visible in its own directory.
if(NOT TARGET ZLIB::ZLIB)
    find_package(ZLIB REQUIRED)
endif()
target_link_libraries(test_loader_metadata PRIVATE nxemu_test_support yuzu_common common fmt::fmt ZLIB::ZLIB)
nxemu_unit_test(test_loader_metadata)

# The SVC ids an NPDM gives native code execution: Switch 1 and Switch 2 signatures, homebrew.
add_executable(test_program_metadata loader_metadata/npdm.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/program_metadata.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs_vector.cpp")
target_include_directories(test_program_metadata PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader" "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_program_metadata PRIVATE nxemu_test_support yuzu_common common fmt::fmt)
nxemu_unit_test(test_program_metadata LINUX)

# Reads past the end of in-memory files and of compressed NCA sections count only what they wrote.
add_executable(test_fs_bounds fs_bounds/bounds.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs_vector.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs_offset.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/fssystem/fssystem_bucket_tree.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/fssystem/fssystem_integrity_verification_storage.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/fssystem/fssystem_pooled_buffer.cpp")
target_include_directories(test_fs_bounds PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_fs_bounds PRIVATE nxemu_test_support yuzu_common common fmt::fmt)
nxemu_unit_test(test_fs_bounds)

# The RomFS built for a game with mods: names that are not ASCII, and empty files.
add_executable(test_romfs_build romfs_build/romfs_build.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/fsmitm_romfsbuild.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/ips_layer.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs_vector.cpp")
target_include_directories(test_romfs_build PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader" "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_romfs_build PRIVATE nxemu_test_support yuzu_common common fmt::fmt)
nxemu_unit_test(test_romfs_build)

# A full Mii database, and the index of its Miis.
set(_mii_files "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/hle/service/mii")
add_executable(test_mii_database mii_database/mii_database.cpp "${_mii_files}/mii_database.cpp"
    "${_mii_files}/mii_database_manager.cpp" "${_mii_files}/types/char_info.cpp"
    "${_mii_files}/types/core_data.cpp" "${_mii_files}/types/raw_data.cpp" "${_mii_files}/types/store_data.cpp")
target_include_directories(test_mii_database PRIVATE $<TARGET_PROPERTY:nxemu-os,INCLUDE_DIRECTORIES>)
target_link_libraries(test_mii_database PRIVATE nxemu_test_support yuzu_common common fmt::fmt Threads::Threads)
nxemu_unit_test(test_mii_database)

# Console motion samples stop once the game takes back the memory they go to.
add_executable(test_seven_six_axis seven_six_axis/seven_six_axis.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-os/hid_core/resources/six_axis/seven_six_axis.cpp")
target_include_directories(test_seven_six_axis PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/seven_six_axis/shims"
    "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/src/nxemu-os")
target_link_libraries(test_seven_six_axis PRIVATE nxemu_test_support yuzu_common common fmt::fmt)
nxemu_unit_test(test_seven_six_axis)

# A service looked up without a host gives a local address.
add_executable(test_local_address local_address/local_address.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/internal_network/network.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/internal_network/network_interface.cpp")
target_include_directories(test_local_address PRIVATE $<TARGET_PROPERTY:nxemu-os,INCLUDE_DIRECTORIES>)
target_link_libraries(test_local_address PRIVATE nxemu_test_support yuzu_common common fmt::fmt Threads::Threads
    $<$<BOOL:${WIN32}>:ws2_32> $<$<BOOL:${WIN32}>:iphlpapi>)
if(UNIX)
    target_compile_definitions(test_local_address PRIVATE YUZU_UNIX=1)
endif()
nxemu_unit_test(test_local_address)

# Patch sets (.nxpatch): in-place and cave sites, relocation of PC-relative cave words, whole-set rejection.
add_executable(test_patch_sets patch_sets/patch_sets.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/patch_sets.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs_vector.cpp")
target_include_directories(test_patch_sets PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader" "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_compile_options(test_patch_sets PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG> $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
target_link_libraries(test_patch_sets PRIVATE nxemu_test_support yuzu_common common fmt::fmt)
nxemu_unit_test(test_patch_sets)

# Hash of the enabled mods' ExeFS patches and cheats, which sets a modded run apart from the game.
add_executable(test_code_mods code_mods/code_mods.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/patch_sets.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs_vector.cpp")
target_include_directories(test_code_mods PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader" "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_compile_options(test_code_mods PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG> $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
target_link_libraries(test_code_mods PRIVATE nxemu_test_support yuzu_common common fmt::fmt)
nxemu_unit_test(test_code_mods)

# Bounded legacy Atmosphere text parser.
add_executable(test_cheat_text_parser cheat_text_parser/cheat_text_parser.cpp)
target_include_directories(test_cheat_text_parser PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os")
target_compile_features(test_cheat_text_parser PRIVATE cxx_std_20)
target_compile_options(test_cheat_text_parser PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG> $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
nxemu_unit_test(test_cheat_text_parser LINUX)

# Global runtime code journal (no emulator or game dependencies).
add_executable(test_cheat_code_journal cheat_code_journal/cheat_code_journal.cpp)
target_include_directories(test_cheat_code_journal PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os")
target_compile_features(test_cheat_code_journal PRIVATE cxx_std_20)
target_compile_options(test_cheat_code_journal PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG> $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
nxemu_unit_test(test_cheat_code_journal LINUX)

add_executable(test_cheat_vm cheat_vm/cheat_vm.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/memory/dmnt_cheat_vm.cpp")
target_include_directories(test_cheat_vm PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os")
target_compile_features(test_cheat_vm PRIVATE cxx_std_20)
target_compile_options(test_cheat_vm PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG> $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
target_link_libraries(test_cheat_vm PRIVATE nxemu_test_support yuzu_common common fmt::fmt)
nxemu_unit_test(test_cheat_vm LINUX)

# Loose ExeFS discovery and safe pruning of large extracted RomFS directories.
add_executable(test_loose_romfs_paths loose_romfs_paths/paths.cpp)
target_include_directories(test_loose_romfs_paths PRIVATE "${CMAKE_SOURCE_DIR}/src/nxemu-loader")
target_compile_features(test_loose_romfs_paths PRIVATE cxx_std_20)
target_compile_options(test_loose_romfs_paths PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG> $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
nxemu_unit_test(test_loose_romfs_paths)

add_executable(test_surface_clip surface_clip/surface_clip.cpp)
target_include_directories(test_surface_clip PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_surface_clip PRIVATE Vulkan::Headers)
nxemu_unit_test(test_surface_clip)

add_executable(test_astc_view_formats astc_view_formats/astc_view_formats.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/compatible_formats.cpp")
target_include_directories(test_astc_view_formats PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-video" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_astc_view_formats PRIVATE nxemu_test_support)
nxemu_unit_test(test_astc_view_formats)

add_executable(test_image_rescaling image_rescaling/image_rescaling.cpp)
target_include_directories(test_image_rescaling PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost")
add_dependencies(test_image_rescaling video_core yuzu_common common)
target_link_libraries(test_image_rescaling PRIVATE nxemu_test_support
    $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common>
    fmt bc_decoder stb_dxt)
nxemu_unit_test(test_image_rescaling)

add_executable(test_image_views_and_slices image_views_and_slices/regression.cpp)
target_include_directories(test_image_views_and_slices PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost")
add_dependencies(test_image_views_and_slices video_core yuzu_common common)
target_link_libraries(test_image_views_and_slices PRIVATE nxemu_test_support
    $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common>
    fmt bc_decoder stb_dxt)
nxemu_unit_test(test_image_views_and_slices)

add_executable(test_swapchain_present_mode swapchain_present_mode/present_mode.cpp)
target_include_directories(test_swapchain_present_mode PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_swapchain_present_mode PRIVATE Vulkan::Headers)
nxemu_unit_test(test_swapchain_present_mode)

add_executable(test_pipeline_layouts pipeline_layouts/layouts.cpp)
target_include_directories(test_pipeline_layouts PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-video" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_pipeline_layouts PRIVATE Vulkan::Headers)
nxemu_unit_test(test_pipeline_layouts)

add_test(NAME test_image_slice_copies COMMAND test_image_views_and_slices --copies)
set_tests_properties(test_image_slice_copies PROPERTIES LABELS unit TIMEOUT 120)

add_executable(test_nce_written_ranges nce_written_ranges/written_ranges.cpp)
target_include_directories(test_nce_written_ranges PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_nce_written_ranges PRIVATE Threads::Threads)
if(NOT MSVC)
    target_compile_options(test_nce_written_ranges PRIVATE -O1 -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(test_nce_written_ranges PRIVATE -fsanitize=address,undefined)
    add_executable(test_gpu_dirty_memory_tsan nce_written_ranges/written_ranges.cpp)
    target_include_directories(test_gpu_dirty_memory_tsan PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_compile_options(test_gpu_dirty_memory_tsan PRIVATE -O1 -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(test_gpu_dirty_memory_tsan PRIVATE -fsanitize=thread)
    target_link_libraries(test_gpu_dirty_memory_tsan PRIVATE Threads::Threads)
    nxemu_unit_test(test_gpu_dirty_memory_tsan LINUX)
endif()
nxemu_unit_test(test_nce_written_ranges LINUX)

# Background readbacks: which ranges keep read protection.
add_executable(test_rare_readbacks rare_readbacks/rare_readbacks.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/rare_readbacks.cpp")
target_include_directories(test_rare_readbacks BEFORE PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/rare_readbacks/stubs" "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/boost")
target_compile_features(test_rare_readbacks PRIVATE cxx_std_20)
nxemu_unit_test(test_rare_readbacks LINUX)

add_executable(test_deferred_readbacks deferred_readbacks/deferred_readbacks.cpp)
target_include_directories(test_deferred_readbacks PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_features(test_deferred_readbacks PRIVATE cxx_std_20)
nxemu_unit_test(test_deferred_readbacks LINUX)

# Readbacks reach guest memory without the cache mutex: what overwrites the same bytes waits.
add_executable(test_readback_publication readback_publication/readback_publication.cpp
    "${CMAKE_SOURCE_DIR}/src/common/spin_lock.cpp")
target_include_directories(test_readback_publication PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_features(test_readback_publication PRIVATE cxx_std_20)
target_link_libraries(test_readback_publication PRIVATE Threads::Threads)
nxemu_unit_test(test_readback_publication LINUX)

add_executable(test_gpu_modified_ranges gpu_modified_ranges/ranges.cpp)
target_include_directories(test_gpu_modified_ranges PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/boost")
nxemu_unit_test(test_gpu_modified_ranges LINUX)

add_executable(test_image_copy_batch image_copy_batch/main.cpp)
target_include_directories(test_image_copy_batch PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/boost")
target_link_libraries(test_image_copy_batch PRIVATE nxemu_test_support Vulkan::Headers)
nxemu_unit_test(test_image_copy_batch LINUX)

add_executable(test_nce_store_thunk nce_store_thunk/store_thunk.cpp)
target_include_directories(test_nce_store_thunk PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_options(test_nce_store_thunk PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG> $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
nxemu_unit_test(test_nce_store_thunk)

# SVC immediates the native code patcher traps, for each guest OS range and in patch set caves.
add_executable(test_nce_svc_range nce_svc_range/svc_range.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-cpu/nce/patcher.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-cpu/nce/decode.cpp")
target_include_directories(test_nce_svc_range BEFORE PRIVATE
    "${CMAKE_SOURCE_DIR}/src/nxemu-cpu"
    "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/external/oaknut/include"
    "${CMAKE_SOURCE_DIR}/external/dynarmic/src" "${CMAKE_SOURCE_DIR}/external/mcl/include"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_nce_svc_range PRIVATE nxemu_test_support merry::mcl)
if(WIN32)
    target_include_directories(test_nce_svc_range PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/nce_svc_range/windows")
endif()
nxemu_unit_test(test_nce_svc_range LINUX)

if(ARCHITECTURE_arm64 AND ANDROID)
    add_executable(test_nce_pointer_auth nce_pointer_auth/pointer_auth_keys.cpp)
    target_include_directories(test_nce_pointer_auth PRIVATE "${CMAKE_SOURCE_DIR}/src/nxemu-cpu")
    target_link_libraries(test_nce_pointer_auth PRIVATE Threads::Threads)
    nxemu_unit_test(test_nce_pointer_auth)
endif()

add_executable(test_storage_pointer_tracking
    storage_pointer_tracking/loops.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_shader_recompiler/ir_opt/global_memory_to_storage_buffer_pass.cpp")
# Exercise multi-chunk pools with consistent ASan container annotations in the
# fixture and the IR code that allocates their instructions.
foreach(source basic_block ir_emitter microinstruction)
    target_sources(test_storage_pointer_tracking PRIVATE
        "${CMAKE_SOURCE_DIR}/src/yuzu_shader_recompiler/frontend/ir/${source}.cpp")
endforeach()
target_include_directories(test_storage_pointer_tracking PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_storage_pointer_tracking PRIVATE nxemu_test_support shader_recompiler yuzu_common)
if(NOT MSVC)
    target_compile_options(test_storage_pointer_tracking PRIVATE
        -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(test_storage_pointer_tracking PRIVATE -fsanitize=address,undefined)
endif()
nxemu_unit_test(test_storage_pointer_tracking)

add_executable(test_empty_storage_warnings storage_pointer_tracking/empty_warnings.cpp)
target_include_directories(test_empty_storage_warnings PRIVATE "${CMAKE_SOURCE_DIR}/src")
nxemu_unit_test(test_empty_storage_warnings)

add_executable(test_surface_atomic_arrays surface_atomic_arrays/coordinates.cpp)
target_include_directories(test_surface_atomic_arrays PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_surface_atomic_arrays PRIVATE nxemu_test_support shader_recompiler yuzu_common)
nxemu_unit_test(test_surface_atomic_arrays)

# BFE against PTX bfe for every position and length, under SPIR-V's poison rules.
add_executable(test_shader_bitfield_extract shader_bitfield_extract/bfe.cpp)
target_include_directories(test_shader_bitfield_extract PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_shader_bitfield_extract PRIVATE nxemu_test_support shader_recompiler yuzu_common)
nxemu_unit_test(test_shader_bitfield_extract)

# BFI against PTX bfi for every position and length, under SPIR-V's poison rules.
add_executable(test_shader_bitfield_insert shader_bitfield_insert/bfi.cpp)
target_include_directories(test_shader_bitfield_insert PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_shader_bitfield_insert PRIVATE nxemu_test_support shader_recompiler yuzu_common)
nxemu_unit_test(test_shader_bitfield_insert)

# Normalized vertex attributes of vertex stages running as compute, against the host's vertex fetch.
add_executable(test_vtg_vertex_formats vtg_vertex_formats/vertex_formats.cpp)
target_include_directories(test_vtg_vertex_formats PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_vtg_vertex_formats PRIVATE nxemu_test_support shader_recompiler yuzu_common)
nxemu_unit_test(test_vtg_vertex_formats)

add_executable(test_alpha_to_coverage_dither alpha_to_coverage_dither/dither.cpp)
target_include_directories(test_alpha_to_coverage_dither PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/boost" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/sirit/include"
    "${CMAKE_SOURCE_DIR}/external/sirit/externals/SPIRV-Headers/include")
add_dependencies(test_alpha_to_coverage_dither shader_recompiler sirit fmt common)
target_link_libraries(test_alpha_to_coverage_dither PRIVATE nxemu_test_support
    $<TARGET_FILE:shader_recompiler> $<TARGET_FILE:sirit> $<TARGET_FILE:fmt> $<TARGET_FILE:common>)
nxemu_unit_test(test_alpha_to_coverage_dither)

add_executable(test_fragment_color_rounding fragment_color_rounding/rounding.cpp)
target_include_directories(test_fragment_color_rounding PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/boost" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/sirit/include"
    "${CMAKE_SOURCE_DIR}/external/sirit/externals/SPIRV-Headers/include")
add_dependencies(test_fragment_color_rounding shader_recompiler sirit fmt common)
target_link_libraries(test_fragment_color_rounding PRIVATE nxemu_test_support
    $<TARGET_FILE:shader_recompiler> $<TARGET_FILE:sirit> $<TARGET_FILE:fmt> $<TARGET_FILE:common>)
nxemu_unit_test(test_fragment_color_rounding)

# SHF, SHR, HMUL2 and HFMA2 edge cases against PTX, under SPIR-V's rules for undefined results.
add_executable(test_shader_funnel_shift shader_alu_edge_cases/shf.cpp)
add_executable(test_shader_shift_right shader_alu_edge_cases/shr.cpp)
add_executable(test_shader_integer_multiply shader_alu_edge_cases/imad.cpp)
add_executable(test_shader_half_fmz shader_alu_edge_cases/half_fmz.cpp)
add_executable(test_shader_numeric_backports shader_alu_edge_cases/numeric_backports.cpp)
foreach(_test test_shader_funnel_shift test_shader_shift_right test_shader_integer_multiply
        test_shader_half_fmz test_shader_numeric_backports)
    target_include_directories(${_test} PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_link_libraries(${_test} PRIVATE nxemu_test_support shader_recompiler yuzu_common)
    nxemu_unit_test(${_test})
endforeach()

# 8/16-bit storage buffer accesses for every device feature combination.
add_executable(test_narrow_storage narrow_storage/narrow_storage.cpp)
target_include_directories(test_narrow_storage PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/boost" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/sirit/include"
    "${CMAKE_SOURCE_DIR}/external/sirit/externals/SPIRV-Headers/include")
add_dependencies(test_narrow_storage shader_recompiler sirit fmt common)
target_link_libraries(test_narrow_storage PRIVATE nxemu_test_support
    $<TARGET_FILE:shader_recompiler> $<TARGET_FILE:sirit> $<TARGET_FILE:fmt> $<TARGET_FILE:common>)
nxemu_unit_test(test_narrow_storage)

# Barrier scopes per stage, and indexed attribute stores next to direct ones.
add_executable(test_spirv_barrier_outputs spirv_barrier_outputs/barrier_outputs.cpp)
target_include_directories(test_spirv_barrier_outputs PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_spirv_barrier_outputs PRIVATE nxemu_test_support shader_recompiler yuzu_common)
nxemu_unit_test(test_spirv_barrier_outputs)

# Undefined values that two ifs in a row on one condition leave: a crash in NVIDIA's compiler.
add_executable(test_spirv_chained_undef spirv_chained_undef/chained_undef.cpp)
target_include_directories(test_spirv_chained_undef PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_spirv_chained_undef PRIVATE nxemu_test_support shader_recompiler yuzu_common)
nxemu_unit_test(test_spirv_chained_undef)

# Compute write tracking: merge placement and decorations of interned array types.
# Shader analysis stops on its own: branch table walks, programs with no end, exponential inlining.
add_executable(test_shader_analysis_bounds shader_analysis_bounds/bounds.cpp)
target_include_directories(test_shader_analysis_bounds PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_shader_analysis_bounds PRIVATE nxemu_test_support shader_recompiler yuzu_common)
nxemu_unit_test(test_shader_analysis_bounds)

# Draws making data for the next ones are recognized from their guest code.
add_executable(test_shader_memory_writes shader_memory_writes/memory_writes.cpp)
target_include_directories(test_shader_memory_writes PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_shader_memory_writes PRIVATE nxemu_test_support shader_recompiler yuzu_common)
nxemu_unit_test(test_shader_memory_writes)

# Tessellation control shaders that store their outputs straight to the output buffer.
add_executable(test_shader_direct_outputs shader_direct_outputs/direct_outputs.cpp)
target_include_directories(test_shader_direct_outputs PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_shader_direct_outputs PRIVATE nxemu_test_support shader_recompiler yuzu_common)
nxemu_unit_test(test_shader_direct_outputs)

add_executable(test_shader_lot7_differential shader_lot7_differential/lot7_differential.cpp)
target_include_directories(test_shader_lot7_differential PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_shader_lot7_differential PRIVATE nxemu_test_support shader_recompiler yuzu_common)
nxemu_unit_test(test_shader_lot7_differential)

add_executable(test_spirv_write_tracking spirv_write_tracking/write_tracking.cpp)
target_include_directories(test_spirv_write_tracking PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_spirv_write_tracking PRIVATE nxemu_test_support shader_recompiler yuzu_common)
nxemu_unit_test(test_spirv_write_tracking)

# Shared and local memory next to laid out arrays of the same type and length.
add_executable(test_spirv_layout_interning spirv_layout_interning/layout_interning.cpp)
target_include_directories(test_spirv_layout_interning PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_spirv_layout_interning PRIVATE nxemu_test_support shader_recompiler yuzu_common)
nxemu_unit_test(test_spirv_layout_interning)

# OpEntryPoint interface lists for every kind of global variable, at SPIR-V 1.3, 1.4 and 1.6.
add_executable(test_spirv_entry_point_interface spirv_entry_point_interface/interface.cpp)
target_include_directories(test_spirv_entry_point_interface PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_spirv_entry_point_interface PRIVATE nxemu_test_support shader_recompiler yuzu_common)
nxemu_unit_test(test_spirv_entry_point_interface)

# Hand-written Maxwell programs: control flow, header inputs, tessellation control outputs, transform
# feedback of the position, 1D gradients, half rounding, scaled multiplies and
# barriers.
add_executable(test_maxwell_programs maxwell_programs/programs.cpp)
target_include_directories(test_maxwell_programs PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_maxwell_programs PRIVATE nxemu_test_support shader_recompiler yuzu_common)
nxemu_unit_test(test_maxwell_programs)

# Shared memory laid out with SPV_KHR_workgroup_memory_explicit_layout only from SPIR-V 1.4.
add_executable(test_spirv_explicit_workgroup_layout
    spirv_explicit_workgroup_layout/explicit_layout.cpp)
target_include_directories(test_spirv_explicit_workgroup_layout PRIVATE
    "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_spirv_explicit_workgroup_layout PRIVATE nxemu_test_support shader_recompiler
    yuzu_common)
nxemu_unit_test(test_spirv_explicit_workgroup_layout)

# Compile unchanged conditional-rendering method bodies with fake GPU dependencies.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(_vertex_input_generated "${CMAKE_CURRENT_BINARY_DIR}/vertex_input")
set(_vertex_input_includes)
foreach(_part update notify format)
    list(APPEND _vertex_input_includes "${_vertex_input_generated}/${_part}.inc")
endforeach()
add_custom_command(
    OUTPUT ${_vertex_input_includes}
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/vertex_input/extract.py"
        "${CMAKE_SOURCE_DIR}" "${_vertex_input_generated}"
    DEPENDS vertex_input/extract.py
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/renderer_vulkan/vk_draw_state.cpp"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/renderer_vulkan/vk_buffer_cache.cpp"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/renderer_vulkan/vk_buffer_cache.h"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/renderer_vulkan/maxwell_to_vk.cpp"
    VERBATIM)
add_executable(test_vertex_input vertex_input/vertex_input.cpp ${_vertex_input_includes})
target_include_directories(test_vertex_input PRIVATE "${_vertex_input_generated}"
    "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_vertex_input PRIVATE nxemu_test_support Vulkan::Headers)
if(NOT MSVC)
    target_compile_options(test_vertex_input PRIVATE
        -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(test_vertex_input PRIVATE -fsanitize=address,undefined)
endif()
nxemu_unit_test(test_vertex_input)

# GetSpan from nxemu-os/core/memory.cpp, extracted unchanged, against a page-by-page oracle.
set(_memory_span_generated "${CMAKE_CURRENT_BINARY_DIR}/memory_span")
add_custom_command(
    OUTPUT "${_memory_span_generated}/free.inc" "${_memory_span_generated}/impl.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/memory_span/extract.py"
        "${CMAKE_SOURCE_DIR}" "${_memory_span_generated}"
    DEPENDS memory_span/extract.py "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/memory.cpp"
    VERBATIM)
add_executable(test_memory_span memory_span/memory_span.cpp
    "${_memory_span_generated}/free.inc" "${_memory_span_generated}/impl.inc")
target_include_directories(test_memory_span PRIVATE "${_memory_span_generated}"
    "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_memory_span PRIVATE nxemu_test_support yuzu_common common fmt)
nxemu_unit_test(test_memory_span)

# CPU write reports from nxemu-os/core/memory.cpp, extracted unchanged: a write that waits for the
# GPU thread holds nothing the GPU thread needs to report the CPU writes it harvests.
set(_rasterizer_write_threads_generated "${CMAKE_CURRENT_BINARY_DIR}/rasterizer_write_threads")
add_custom_command(
    OUTPUT "${_rasterizer_write_threads_generated}/impl.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/rasterizer_write_threads/extract.py"
        "${CMAKE_SOURCE_DIR}" "${_rasterizer_write_threads_generated}"
    DEPENDS rasterizer_write_threads/extract.py "${CMAKE_SOURCE_DIR}/src/nxemu-os/core/memory.cpp"
    VERBATIM)
add_executable(test_rasterizer_write_threads rasterizer_write_threads/writes.cpp
    "${_rasterizer_write_threads_generated}/impl.inc")
target_include_directories(test_rasterizer_write_threads PRIVATE
    "${_rasterizer_write_threads_generated}" "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_rasterizer_write_threads PRIVATE Threads::Threads)
nxemu_unit_test(test_rasterizer_write_threads)

# The production check for uploads that run early, against copies that submit halfway
set(_upload_reorder_dir "${CMAKE_CURRENT_BINARY_DIR}/upload_reorder")
set(_upload_reorder_vulkan "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/renderer_vulkan")
file(MAKE_DIRECTORY "${_upload_reorder_dir}")
add_custom_command(OUTPUT "${_upload_reorder_dir}/upload_reorder.inc" "${_upload_reorder_dir}/image_copy.inc"
        "${_upload_reorder_dir}/metal_usage.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/upload_reorder/extract.py"
        "${CMAKE_SOURCE_DIR}" "${_upload_reorder_dir}/upload_reorder.inc"
    DEPENDS upload_reorder/extract.py "${_upload_reorder_vulkan}/vk_buffer_cache.cpp"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/accelerate_dma.h" "${_upload_reorder_vulkan}/vk_query_cache.cpp"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/renderer_metal/mtl_buffer_cache.cpp"
    VERBATIM)
add_executable(test_upload_reorder upload_reorder/upload_reorder.cpp
    "${_upload_reorder_dir}/upload_reorder.inc" "${_upload_reorder_dir}/image_copy.inc"
    "${_upload_reorder_dir}/metal_usage.inc")
target_include_directories(test_upload_reorder PRIVATE "${_upload_reorder_dir}"
    "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_upload_reorder PRIVATE nxemu_test_support Vulkan::Headers)
nxemu_unit_test(test_upload_reorder)

set(_conditional_generated "${CMAKE_CURRENT_BINARY_DIR}/conditional_rendering")
add_custom_command(
    OUTPUT "${_conditional_generated}/engine.inc" "${_conditional_generated}/runtime.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/conditional_rendering/extract.py"
        "${CMAKE_SOURCE_DIR}" "${_conditional_generated}"
    DEPENDS conditional_rendering/extract.py
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/engines/maxwell_3d.cpp"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/engines/maxwell_3d.h"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/dma_pusher.cpp"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/renderer_vulkan/vk_query_cache.cpp"
    VERBATIM)
foreach(_part engine runtime)
    add_executable(test_conditional_${_part} conditional_rendering/${_part}.cpp
        "${_conditional_generated}/${_part}.inc")
    target_include_directories(test_conditional_${_part} PRIVATE "${_conditional_generated}"
        "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/src/nxemu-video" "${CMAKE_SOURCE_DIR}/external/boost"
        "${CMAKE_SOURCE_DIR}/external/fmt/include")
    target_link_libraries(test_conditional_${_part} PRIVATE nxemu_test_support Vulkan::Headers)
    if(NOT MSVC)
        target_compile_options(test_conditional_${_part} PRIVATE
            -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
        target_link_options(test_conditional_${_part} PRIVATE -fsanitize=address,undefined)
    endif()
    nxemu_unit_test(test_conditional_${_part})
endforeach()
target_sources(test_conditional_engine PRIVATE
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/ir/maxwell_lowering.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/ir/state_changes.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/surface.cpp")

# NCE write fault coalescing: production write streams and BufferCache::WriteMemoryAhead
# against a page model
set(_nce_write_streams_generated "${CMAKE_CURRENT_BINARY_DIR}/nce_write_streams")
add_custom_command(
    OUTPUT "${_nce_write_streams_generated}/write_memory_ahead.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/nce_write_streams/extract.py"
        "${CMAKE_SOURCE_DIR}" "${_nce_write_streams_generated}"
    DEPENDS nce_write_streams/extract.py
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/buffer_cache/buffer_cache.h"
    VERBATIM)
add_executable(test_nce_write_streams nce_write_streams/streams.cpp
    "${_nce_write_streams_generated}/write_memory_ahead.inc")
target_include_directories(test_nce_write_streams PRIVATE "${_nce_write_streams_generated}"
    "${CMAKE_SOURCE_DIR}/src")
if(NOT MSVC)
    target_compile_options(test_nce_write_streams PRIVATE
        -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(test_nce_write_streams PRIVATE -fsanitize=address,undefined)
endif()
nxemu_unit_test(test_nce_write_streams LINUX)

add_executable(test_guest_page_protection guest_page_protection/protection.cpp)
target_include_directories(test_guest_page_protection PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os")
target_compile_features(test_guest_page_protection PRIVATE cxx_std_20)
nxemu_unit_test(test_guest_page_protection LINUX)

option(NXEMU_BUILD_VTG_GPU_TESTS "Build the manual headless Vulkan test of indirect draws running as compute" OFF)
if(NXEMU_BUILD_VTG_GPU_TESTS)
    add_executable(test_vtg_indirect_gpu vtg_indirect/vtg_indirect_gpu.cpp
        "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_settings.cpp"
        "${CMAKE_SOURCE_DIR}/src/nxemu-video/video_enum_strings.cpp")
    target_include_directories(test_vtg_indirect_gpu PRIVATE "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/src/nxemu-video"
        "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost")
    add_dependencies(test_vtg_indirect_gpu video_core yuzu_common common shader_recompiler sirit)
    target_link_libraries(test_vtg_indirect_gpu PRIVATE nxemu_test_support video_core
        Vulkan::Headers Vulkan::UtilityHeaders GPUOpen::VulkanMemoryAllocator ${CMAKE_DL_LIBS})
endif()

# Execute the production texture pass, including wrapped U32 guest addresses.
add_executable(test_strided_handles strided_handles/handles.cpp)
target_include_directories(test_strided_handles PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/boost" "${CMAKE_SOURCE_DIR}/external/fmt/include")
add_dependencies(test_strided_handles shader_recompiler sirit fmt common)
target_link_libraries(test_strided_handles PRIVATE nxemu_test_support
    $<TARGET_FILE:shader_recompiler> $<TARGET_FILE:sirit> $<TARGET_FILE:fmt> $<TARGET_FILE:common>)
nxemu_unit_test(test_strided_handles)

# Built from source: linking shader_recompiler.lib defines fmt twice with the test stubs on MSVC.
add_executable(test_texture_query_type texture_query_type/query_type.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_shader_recompiler/ir_opt/constant_propagation_pass.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_shader_recompiler/ir_opt/pixel_local_read_pass.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_shader_recompiler/ir_opt/texture_pass.cpp")
foreach(source attribute basic_block condition flow_test ir_emitter microinstruction opcodes patch program type value)
    target_sources(test_texture_query_type PRIVATE
        "${CMAKE_SOURCE_DIR}/src/yuzu_shader_recompiler/frontend/ir/${source}.cpp")
endforeach()
target_include_directories(test_texture_query_type PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/boost" "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_texture_query_type PRIVATE nxemu_test_support)
nxemu_unit_test(test_texture_query_type LINUX)

add_executable(test_numeric_type_variants texture_query_type/numeric_variants.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/surface.cpp")
target_include_directories(test_numeric_type_variants PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-video" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_numeric_type_variants PRIVATE nxemu_test_support)
nxemu_unit_test(test_numeric_type_variants LINUX)

# Differential tests execute the production DMA and Maxwell register methods.
set(_gpu_commands_generated "${CMAKE_CURRENT_BINARY_DIR}/gpu_commands")
add_custom_command(
    OUTPUT "${_gpu_commands_generated}/engine.inc" "${_gpu_commands_generated}/dma.inc"
        "${_gpu_commands_generated}/baseline.inc" "${_gpu_commands_generated}/stream.inc"
        "${_gpu_commands_generated}/queue.inc" "${_gpu_commands_generated}/stop.inc"
        "${_gpu_commands_generated}/writes.inc" "${_gpu_commands_generated}/probe.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/gpu_commands/extract.py"
        "${CMAKE_SOURCE_DIR}" "${_gpu_commands_generated}"
    DEPENDS gpu_commands/extract.py gpu_commands/baseline.inc
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/engines/maxwell_3d.h"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/engines/maxwell_3d.cpp"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/dma_pusher.cpp"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/gpu_thread.h"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/gpu_thread.cpp"
    VERBATIM)
add_executable(test_gpu_commands gpu_commands/commands.cpp gpu_commands/queue_tests.cpp
    gpu_commands/command_stream.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/ir/maxwell_lowering.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/ir/state_changes.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/surface.cpp"
    "${_gpu_commands_generated}/engine.inc" "${_gpu_commands_generated}/dma.inc"
    "${_gpu_commands_generated}/baseline.inc" "${_gpu_commands_generated}/stream.inc"
        "${_gpu_commands_generated}/queue.inc" "${_gpu_commands_generated}/stop.inc"
        "${_gpu_commands_generated}/writes.inc")
target_include_directories(test_gpu_commands PRIVATE "${_gpu_commands_generated}"
    "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/src/nxemu-video" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_gpu_commands PRIVATE nxemu_test_support)
if(NOT MSVC)
    target_compile_options(test_gpu_commands PRIVATE
        -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(test_gpu_commands PRIVATE -fsanitize=address,undefined)
endif()
nxemu_unit_test(test_gpu_commands)
set_tests_properties(test_gpu_commands PROPERTIES TIMEOUT 30)

# The production Maxwell3D without a GPU: the commands the rasterizer gets. Not on macOS, where
# linking the whole video core with the test stubs is not checked.
if(NOT APPLE)
    add_executable(test_engine_commands gpu_commands/engine_commands.cpp)
    target_include_directories(test_engine_commands PRIVATE "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/src/nxemu-video"
        "${CMAKE_SOURCE_DIR}/external/fmt/include" "${CMAKE_SOURCE_DIR}/external/boost")
    target_link_libraries(test_engine_commands PRIVATE nxemu_test_support video_core)
    nxemu_unit_test(test_engine_commands)
endif()

add_executable(test_texture_lru texture_hotpaths/lru.cpp)
target_include_directories(test_texture_lru PRIVATE "${CMAKE_SOURCE_DIR}/src")
nxemu_unit_test(test_texture_lru LINUX)

set(_texture_hotpaths_generated "${CMAKE_CURRENT_BINARY_DIR}/texture_hotpaths")
add_custom_command(
    OUTPUT "${_texture_hotpaths_generated}/regions.inc" "${_texture_hotpaths_generated}/pages.inc"
        "${_texture_hotpaths_generated}/descriptors.inc"
        "${_texture_hotpaths_generated}/descriptor_members.inc"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/texture_hotpaths/extract.py"
        "${CMAKE_SOURCE_DIR}" "${_texture_hotpaths_generated}"
    DEPENDS texture_hotpaths/extract.py
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/texture_cache/texture_cache.h"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/texture_cache/texture_cache_base.h"
    VERBATIM)
add_executable(test_texture_regions texture_hotpaths/regions.cpp
    "${_texture_hotpaths_generated}/regions.inc" "${_texture_hotpaths_generated}/pages.inc")
target_include_directories(test_texture_regions PRIVATE "${_texture_hotpaths_generated}"
    "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/external/boost"
    "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_texture_regions PRIVATE nxemu_test_support)
if(NOT MSVC)
    target_compile_options(test_texture_regions PRIVATE
        -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(test_texture_regions PRIVATE -fsanitize=address,undefined)
endif()
nxemu_unit_test(test_texture_regions)

add_executable(test_texture_descriptors texture_hotpaths/descriptors.cpp
    "${_texture_hotpaths_generated}/descriptors.inc"
    "${_texture_hotpaths_generated}/descriptor_members.inc")
target_include_directories(test_texture_descriptors PRIVATE "${_texture_hotpaths_generated}"
    "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_texture_descriptors PRIVATE nxemu_test_support)
if(NOT MSVC)
    target_compile_options(test_texture_descriptors PRIVATE
        -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(test_texture_descriptors PRIVATE -fsanitize=address,undefined)
endif()
nxemu_unit_test(test_texture_descriptors)

add_executable(test_mapping_continuity mapping_continuity/mapping.cpp)
target_include_directories(test_mapping_continuity PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/boost")
add_dependencies(test_mapping_continuity video_core yuzu_common common)
target_link_libraries(test_mapping_continuity PRIVATE nxemu_test_support
    $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common>
    fmt bc_decoder stb_dxt)
nxemu_unit_test(test_mapping_continuity)

add_executable(test_mapping_changes mapping_changes/mapping_changes.cpp)
target_include_directories(test_mapping_changes PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/boost")
add_dependencies(test_mapping_changes video_core yuzu_common common)
target_link_libraries(test_mapping_changes PRIVATE nxemu_test_support
    $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common>
    fmt bc_decoder stb_dxt)
nxemu_unit_test(test_mapping_changes)

add_executable(test_range_containers range_containers/ranges.cpp)
target_include_directories(test_range_containers PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/boost")
if(NOT MSVC)
    target_compile_options(test_range_containers PRIVATE -O1 -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(test_range_containers PRIVATE -fsanitize=address,undefined)
endif()
nxemu_unit_test(test_range_containers)

add_executable(test_lot5_buffer_transfers lot5_buffer_transfers/lot5_buffer_transfers.cpp)
target_include_directories(test_lot5_buffer_transfers PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/boost")
add_dependencies(test_lot5_buffer_transfers video_core yuzu_common common)
target_link_libraries(test_lot5_buffer_transfers PRIVATE nxemu_test_support
    $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common>
    fmt bc_decoder stb_dxt)
nxemu_unit_test(test_lot5_buffer_transfers)

add_executable(test_lot6_texture_updates lot6_texture_updates/lot6_texture_updates.cpp)
target_include_directories(test_lot6_texture_updates PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/boost")
add_dependencies(test_lot6_texture_updates video_core yuzu_common common)
target_link_libraries(test_lot6_texture_updates PRIVATE nxemu_test_support
    $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common>
    fmt bc_decoder stb_dxt)
nxemu_unit_test(test_lot6_texture_updates)

add_executable(test_reinterpret_copies reinterpret_copies/reinterpret_copies.cpp)
target_include_directories(test_reinterpret_copies PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/boost")
add_dependencies(test_reinterpret_copies video_core yuzu_common common)
target_link_libraries(test_reinterpret_copies PRIVATE nxemu_test_support
    $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common>
    fmt bc_decoder stb_dxt)
nxemu_unit_test(test_reinterpret_copies)

add_executable(test_array_mip_footprint array_mip_footprint/footprint.cpp)
target_include_directories(test_array_mip_footprint PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/boost")
add_dependencies(test_array_mip_footprint video_core yuzu_common common)
target_link_libraries(test_array_mip_footprint PRIVATE nxemu_test_support
    $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common>
    fmt bc_decoder stb_dxt)
nxemu_unit_test(test_array_mip_footprint)

# BufferCache::CreateBuffer and its helpers, copied unchanged, over a fake runtime that fails.
set(_buffer_replacement_inc "${CMAKE_CURRENT_BINARY_DIR}/buffer_replacement/buffer_replacement.inc")
add_custom_command(OUTPUT "${_buffer_replacement_inc}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/buffer_replacement/extract.py"
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/buffer_cache/buffer_cache.h"
        "${_buffer_replacement_inc}"
    DEPENDS buffer_replacement/extract.py
        "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/buffer_cache/buffer_cache.h"
    VERBATIM)
add_executable(test_buffer_replacement buffer_replacement/buffer_replacement.cpp
    frame_journal/disabled.cpp "${_buffer_replacement_inc}")
target_include_directories(test_buffer_replacement PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/buffer_replacement" "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/external/boost" "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_buffer_replacement PRIVATE nxemu_test_support fmt::fmt)
nxemu_unit_test(test_buffer_replacement LINUX)

add_executable(test_gpu_modified_protection gpu_modified_ranges/protection.cpp)
target_include_directories(test_gpu_modified_protection PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/boost")
add_dependencies(test_gpu_modified_protection video_core yuzu_common common)
target_link_libraries(test_gpu_modified_protection PRIVATE nxemu_test_support
    $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common>
    fmt bc_decoder stb_dxt)
nxemu_unit_test(test_gpu_modified_protection)

add_executable(test_in_place_reads gpu_modified_ranges/in_place.cpp)
target_include_directories(test_in_place_reads PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/boost")
add_dependencies(test_in_place_reads video_core yuzu_common common)
target_link_libraries(test_in_place_reads PRIVATE nxemu_test_support
    $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common>
    fmt bc_decoder stb_dxt)
nxemu_unit_test(test_in_place_reads)

add_executable(test_constant_uploads constant_uploads/upload.cpp)
target_include_directories(test_constant_uploads PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/boost")
add_dependencies(test_constant_uploads video_core yuzu_common common)
target_link_libraries(test_constant_uploads PRIVATE nxemu_test_support
    $<TARGET_FILE:video_core> $<TARGET_FILE:yuzu_common> $<TARGET_FILE:common>
    fmt bc_decoder stb_dxt)
nxemu_unit_test(test_constant_uploads)

# Each test suite owns its build and CTest registration.
file(GLOB unit_suites RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/*/CMakeLists.txt")
foreach(suite IN LISTS unit_suites)
    get_filename_component(suite_directory "${suite}" DIRECTORY)
    add_subdirectory("${suite_directory}")
endforeach()

# Link the real loader module on platforms where its C++ symbols are exported.
if(UNIX)
    add_executable(test_sparse_loader sparse_loader/sparse_loader.cpp)
    target_include_directories(test_sparse_loader PRIVATE "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/src/nxemu-loader" "${CMAKE_SOURCE_DIR}/external/boost")
    target_link_libraries(test_sparse_loader PRIVATE nxemu-loader fmt::fmt)
    nxemu_unit_test(test_sparse_loader)
endif()
