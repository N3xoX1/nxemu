# SPDX-FileCopyrightText: 2018 yuzu Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

add_subdirectory(host_shaders)

option(NXEMU_BUILD_FSR_TESTS "Build scaling and graphics profile regression tests" OFF)

if(NXEMU_BUILD_FSR_TESTS)
    foreach(_profile_variant IN ITEMS enabled disabled)
        add_executable(nxemu_profile_${_profile_variant}_tests
            ../../tests/fsr/profile_tests.cpp ../../tests/common/assert_stubs.cpp ../nxemu-video/video_enum_strings.cpp)
        target_include_directories(nxemu_profile_${_profile_variant}_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
        target_link_libraries(nxemu_profile_${_profile_variant}_tests PRIVATE yuzu_common)
        if(_profile_variant STREQUAL "disabled")
            target_compile_definitions(nxemu_profile_${_profile_variant}_tests PRIVATE NXEMU_TEST_DISABLE_CMAA2=1)
        endif()
        add_test(NAME nxemu_profile_${_profile_variant} COMMAND nxemu_profile_${_profile_variant}_tests)
    endforeach()
    add_executable(nxemu_reconstruction_tests ../../tests/fsr/reconstruction_tests.cpp ../../tests/common/assert_stubs.cpp ../../tests/common/support_stubs.cpp)
    target_include_directories(nxemu_reconstruction_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(nxemu_reconstruction_tests PRIVATE shader_recompiler yuzu_common)
    add_test(NAME nxemu_reconstruction COMMAND nxemu_reconstruction_tests)
    add_test(NAME nxemu_reconstruction_disabled COMMAND nxemu_reconstruction_tests --disabled)
    set_tests_properties(nxemu_reconstruction_disabled PROPERTIES
        ENVIRONMENT "NXEMU_HALF_RATE_RECONSTRUCTION=0")
    add_executable(nxemu_fsr_diagnostics_tests ../../tests/fsr/diagnostics_tests.cpp)
    target_include_directories(nxemu_fsr_diagnostics_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
    add_test(NAME nxemu_fsr_diagnostics COMMAND nxemu_fsr_diagnostics_tests)
    get_filename_component(_fsr_glslang_bin "${GLSLANGVALIDATOR}" DIRECTORY)
    find_library(NXEMU_FSR_VULKAN_LOADER NAMES vulkan-1 vulkan
        HINTS "${_fsr_glslang_bin}/../Lib" "$ENV{VULKAN_SDK}/Lib")
    if(NXEMU_FSR_VULKAN_LOADER)
        add_executable(nxemu-downscale-sharpen-tests ../../tests/fsr/downscale_sharpen_tests.cpp ../../tests/common/assert_stubs.cpp fsr.cpp)
        add_dependencies(nxemu-downscale-sharpen-tests host_shaders)
        target_include_directories(nxemu-downscale-sharpen-tests PRIVATE ${PROJECT_SOURCE_DIR}/src ${HOST_SHADERS_INCLUDE})
        target_link_libraries(nxemu-downscale-sharpen-tests PRIVATE Vulkan::Headers ${NXEMU_FSR_VULKAN_LOADER} yuzu_common)
        add_test(NAME nxemu_downscale_sharpen COMMAND nxemu-downscale-sharpen-tests)
    endif()
endif()

option(NXEMU_ENABLE_ANDROID_MEDIACODEC
       "Use Android MediaCodec for H.264/VP9 NVDEC GPU decoding" ${ANDROID})

add_library(video_core STATIC
    address_types.h
    command_header.h
    command_stream.h
    pipeline_cache_store.cpp
    pipeline_cache_store.h
    shader_profile_audit.h
    shader_profile_location.h
    shader_profile_runtime.h
    shader_profile_sph.h
    shader_profile_import_status.h
    shader_profile_identity.h
    shader_profile_candidate_budget.h
    shader_profile_reuse.h
    shader_profile_context.h
    shader_profile_layout.h
    shader_profile_limits.h
    shader_profile_versions.h
    shader_profile_provenance.h
    shader_profile_publication.h
    shader_profile_file_stamp.h
    shared_shader_bytes.h
    shader_profile_text.h
    shader_profile_validation.h
    renderer_vulkan/startup_pipeline_variants.h
    shader_profile.cpp
    shader_profile.h
    shader_profile_hash.h
    shader_profile_metrics.h
    shader_profile_resources.h
    shader_profile_search.h
    shader_profile_journal.h
    shader_profile_export.cpp
    shader_profile_export.h
    shader_profile_discovery.cpp
    shader_profile_discovery.h
    shader_profile_harvest.cpp
    shader_profile_harvest.h
    shader_profile_prebuild.cpp
    shader_profile_prebuild.h
    shader_profile_program.h
    shader_profile_static.cpp
    shader_profile_static.h
    shader_profile_unity.cpp
    shader_profile_unity.h
    shader_profile_unreal.cpp
    shader_profile_unreal.h
    shader_profile_archives.cpp
    shader_profile_archives.h
    shader_profile_lzma.cpp
    shader_profile_lzma.h
    shader_profile_bytes.h
    shader_profile_contents.h
    shader_profile_game_search.cpp
    shader_profile_pairs.cpp
    shader_profile_pairs.h
    shader_profile_parallel.cpp
    shader_profile_parallel.h
    shader_profile_nx.cpp
    shader_profile_nx.h
    shader_profile_compact.cpp
    shader_profile_guest_state.cpp
    shader_profile_guest_state.h
    shader_profile_compact.h
    shader_profile_codec.cpp
    shader_profile_codec.h
    renderer_vulkan/guest_pipeline_recipe_probe.h
    guest_pipeline_recorder.h
    guest_pipeline_registers.cpp
    guest_pipeline_state.cpp
    guest_pipeline_registers.h
    guest_pipeline_state.h
    numeric_type_variants.h
    android/performance_hint.cpp
    android/performance_hint.h
    buffer_cache/buffer_base.h
    coherence/guest_readbacks.h
    coherence/manager.cpp
    coherence/manager.h
    coherence/physical_dependencies.cpp
    coherence/physical_dependencies.h
    ir/block_delta.h
    ir/buffer_access.h
    ir/buffer_transfer_batch.h
    ir/compute_batch_tracker.h
    ir/depth_compare.h
    ir/draw_blocks.h
    ir/transfer_command.h
    ir/compute_command.h
    ir/control_command.h
    ir/ir_types.h
    ir/block_sender.h
    ir/graphics_state.cpp
    ir/graphics_state.h
    ir/ir_stats.h
    ir/maxwell_checks.cpp
    ir/maxwell_checks.h
    ir/maxwell_frontend.cpp
    ir/maxwell_frontend.h
    ir/maxwell_lowering.cpp
    ir/maxwell_lowering.h
    ir/state_changes.cpp
    ir/state_changes.h
    ir/program_table.h
    lifetime/resource_lifetime.cpp
    lifetime/resource_lifetime.h
    bindings/draw_bindings.h
    buffer_cache/buffer_cache_base.h
    buffer_cache/copy_ranges.h
    buffer_cache/buffer_cache.cpp
    buffer_cache/buffer_cache.h
    buffer_cache/index_expansion.h
    buffer_cache/memory_tracker_base.h
    buffer_cache/readback_reference.h
    buffer_cache/deferred_readbacks.h
    buffer_cache/readback_publication.h
    buffer_cache/readback_shadow.h
    buffer_cache/transfer_profile.h
    buffer_cache/uniform_prefetch_ring.h
    buffer_cache/usage_tracker.h
    buffer_cache/view_index.h
    buffer_cache/word_manager.h
    buffer_writes.h
    cache_types.h
    flush_region_cache_filter.h
    frame_hold.h
    capture.h
    cbuf_size_dependencies.h
    cdma_pusher.cpp
    cdma_pusher.h
    completed_keys.h
    composite_request.h
    capture/gpu_capture.cpp
    capture/gpu_capture.h
    capture/gpu_capture_format.h
    capture/gpu_capture_state.cpp
    capture/gpu_capture_state.h
    compatible_formats.cpp
    compatible_formats.h
    control/channel_state.cpp
    control/channel_state.h
    control/channel_state_cache.cpp
    control/channel_state_cache.h
    control/scheduler.cpp
    control/scheduler.h
    dirty_flags.cpp
    dirty_flags.h
    display_pace.h
    dma_pusher.cpp
    dma_pusher.h
    engines/sw_blitter/blitter.cpp
    engines/sw_blitter/blitter.h
    engines/sw_blitter/converter.cpp
    engines/sw_blitter/converter.h
    engines/algorithm.h
    engines/draw_manager.cpp
    engines/draw_manager.h
    engines/engine_interface.h
    engines/engine_upload.cpp
    engines/engine_upload.h
    engines/execution_mask.h
    engines/fast_copy.h
    engines/fermi_2d.cpp
    engines/fermi_2d.h
    engines/kepler_compute.cpp
    engines/kepler_compute.h
    engines/kepler_memory.cpp
    engines/kepler_memory.h
    engines/maxwell_3d.cpp
    engines/maxwell_3d.h
    engines/maxwell_dma.cpp
    engines/maxwell_dma.h
    engines/puller.cpp
    engines/puller.h
    engines/register_changes.h
    engines/word_stream.h
    framebuffer_config.cpp
    framebuffer_config.h
    frontend/emu_window.cpp
    frontend/emu_window.h
    frontend/framebuffer_layout.cpp
    frontend/framebuffer_layout.h
    frontend/graphics_context.h
    fsr.cpp
    fsr.h
    host1x/codecs/codec.cpp
    host1x/codecs/codec.h
    host1x/codecs/h264.cpp
    host1x/codecs/h264.h
    host1x/codecs/stream.cpp
    host1x/codecs/stream.h
    host1x/codecs/vp8.cpp
    host1x/codecs/vp8.h
    host1x/codecs/vp9.cpp
    host1x/codecs/vp9.h
    host1x/codecs/vp9_types.h
    host1x/ffmpeg/ffmpeg.cpp
    host1x/ffmpeg/ffmpeg.h
    host1x/control.cpp
    host1x/control.h
    host1x/gpu_device_memory_manager.cpp
    host1x/gpu_device_memory_manager.h
    host1x/host1x.cpp
    host1x/host1x.h
    host1x/nvdec.cpp
    host1x/nvdec.h
    host1x/nvdec_common.h
    host1x/sync_manager.cpp
    host1x/sync_manager.h
    host1x/syncpoint_manager.cpp
    host1x/syncpoint_manager.h
    host1x/vic.cpp
    host1x/vic.h
    macro/container_hash.h
    macro/macro.cpp
    macro/macro.h
    macro/macro_hle.cpp
    macro/macro_hle.h
    macro/macro_interpreter.cpp
    macro/macro_interpreter.h
    macro/macro_jit_state.h
    coalesced_memory_copy.h
    differential_memory_copy.h
    fence_manager.h
    fence_profile.h
    frame_journal.h
    frame_log.cpp
    frame_log.h
    gpu.cpp
    gpu.h
    gpu_ticks.h
    gpu_state.cpp
    gpu_state.h
    gpu_thread.cpp
    gpu_thread.h
    guest_memory.h
    invalidation_accumulator.h
    lock_order.cpp
    lock_order.h
    lru_cache.h
    memory_budget.h
    loading_detector.h
    mapping_changes.cpp
    mapping_changes.h
    memory_manager.cpp
    memory_manager.h
    multi_level_page_table.cpp
    multi_level_page_table.h
    parallel_readback_copy.h
    pointer_windows.cpp
    pointer_windows.h
    precompiled_headers.h
    default_presentation_profile.cpp
    default_presentation_profile.h
    present.h
    present_push_constants.h
    present_sharpening.h
    area_sampling.h
    program_match.h
    pte_kind.h
    range_map.h
    range_mutex.h
    recursive_mutex.h
    slot_vector.h
    staging_buffer_pool.h
    query_cache/bank_base.h
    query_cache/pending_results.h
    query_cache/query_bank_operations.h
    query_cache/object_pool.h
    query_cache/pending_payloads.h
    query_cache/query_base.h
    query_cache/query_cache_base.h
    query_cache/query_cache.h
    query_cache/query_stream.h
    query_cache/types.h
    rare_readbacks.cpp
    rare_readbacks.h
    accelerate_dma.h
    host_runtime_core.h
    rasterizer_core.h
    rasterizer_interface.h
    renderer_base.cpp
    renderer_base.h
    renderer_null/null_rasterizer.cpp
    renderer_null/null_rasterizer.h
    renderer_null/renderer_null.cpp
    renderer_null/renderer_null.h
    renderer_vulkan/present/anti_alias_pass.h
    renderer_vulkan/present/filters.cpp
    renderer_vulkan/present/filters.h
    renderer_vulkan/present/fsr.cpp
    renderer_vulkan/present/fsr.h
    renderer_vulkan/present/catmull_pass.cpp
    renderer_vulkan/present/catmull_pass.h
    renderer_vulkan/present/fxaa.cpp
    renderer_vulkan/present/fxaa.h
    renderer_vulkan/present/layer.cpp
    renderer_vulkan/present/layer.h
    renderer_vulkan/present/scale_capture.h
    renderer_vulkan/present/scale_trace.h
    renderer_vulkan/present/smaa.cpp
    renderer_vulkan/present/smaa.h
    renderer_vulkan/present/util.cpp
    renderer_vulkan/present/util.h
    renderer_vulkan/present/window_adapt_pass.cpp
    renderer_vulkan/present/window_adapt_pass.h
    renderer_vulkan/blit_image.cpp
    renderer_vulkan/blit_image.h
    renderer_vulkan/compute_pipeline_table.h
    descriptor_lookup.h
    renderer_vulkan/descriptor_limits.h
    renderer_vulkan/descriptor_copy_cache.h
    renderer_vulkan/descriptor_payload.h
    renderer_vulkan/draw_params.h
    renderer_vulkan/graphics_pipeline_key.h
    renderer_vulkan/ir_to_vk.h
    renderer_vulkan/ir_to_vk.cpp
    renderer_vulkan/maxwell_to_vk.cpp
    renderer_vulkan/maxwell_to_vk.h
    renderer_vulkan/pipeline_helper.h
    renderer_vulkan/pipeline_statistics.cpp
    renderer_vulkan/pipeline_statistics.h
    renderer_vulkan/pipeline_transitions.h
    renderer_vulkan/renderer_vulkan.h
    renderer_vulkan/renderer_vulkan.cpp
    renderer_vulkan/vk_blit_screen.cpp
    renderer_vulkan/vk_blit_screen.h
    renderer_vulkan/vk_buffer_cache_base.cpp
    renderer_vulkan/vk_buffer_cache.cpp
    renderer_vulkan/vk_buffer_cache.h
    renderer_vulkan/vk_command_pool.cpp
    renderer_vulkan/vk_command_pool.h
    renderer_vulkan/vk_compute_pass.cpp
    renderer_vulkan/vk_compute_pass.h
    renderer_vulkan/vk_depth_stencil_download.h
    renderer_vulkan/vk_compute_pipeline.cpp
    renderer_vulkan/vk_compute_pipeline.h
    renderer_vulkan/vk_descriptor_pool.cpp
    renderer_vulkan/vk_descriptor_pool.h
    renderer_vulkan/vk_runtime_texture_table.cpp
    renderer_vulkan/vk_runtime_texture_table.h
    renderer_vulkan/vk_display.cpp
    renderer_vulkan/vk_display.h
    renderer_vulkan/vk_draw_state.cpp
    renderer_vulkan/vk_draw_state.h
    renderer_vulkan/vk_draw_verify.cpp
    renderer_vulkan/vk_fence_manager.h
    renderer_vulkan/vk_clock_waker.cpp
    renderer_vulkan/vk_clock_waker.h
    renderer_vulkan/vk_gpu_timer.cpp
    renderer_vulkan/vk_gpu_timer.h
    renderer_vulkan/vk_pass_counters.h
    renderer_vulkan/vk_pass_profile.h
    renderer_vulkan/vk_graphics_pipeline.cpp
    renderer_vulkan/vk_graphics_pipeline.h
    renderer_vulkan/vk_master_semaphore.cpp
    renderer_vulkan/vk_image_copy_batch.h
    renderer_vulkan/vk_master_semaphore.h
    renderer_vulkan/vk_pipeline_cache.cpp
    renderer_vulkan/vk_pipeline_cache.h
    renderer_vulkan/vk_present_manager.cpp
    renderer_vulkan/vk_present_manager.h
    renderer_vulkan/vk_present_timer.cpp
    renderer_vulkan/vk_present_timer.h
    renderer_vulkan/vk_query_cache.cpp
    renderer_vulkan/vk_query_cache.h
    renderer_vulkan/vk_query_copy.h
    renderer_vulkan/vk_rasterizer.cpp
    renderer_vulkan/vk_rasterizer.h
    renderer_vulkan/vk_render_pass_cache.cpp
    renderer_vulkan/vk_render_pass_cache.h
    renderer_vulkan/vk_resource_pool.cpp
    renderer_vulkan/vk_resource_pool.h
    renderer_vulkan/vk_bindless_heap.cpp
    renderer_vulkan/vk_bindless_heap.h
    renderer_vulkan/vk_scheduler.cpp
    renderer_vulkan/vk_scheduler.h
    renderer_vulkan/vk_shader_util.cpp
    renderer_vulkan/vk_shader_util.h
    renderer_vulkan/vk_staging_buffer_pool.cpp
    renderer_vulkan/vk_staging_buffer_pool.h
    renderer_vulkan/vk_state_tracker.cpp
    renderer_vulkan/vk_state_tracker.h
    renderer_vulkan/vk_swapchain.cpp
    renderer_vulkan/vk_swapchain.h
    renderer_vulkan/swapchain_formats.h
    renderer_vulkan/present_recovery.h
    renderer_vulkan/quad_index_table.h
    renderer_vulkan/vk_texture_cache.cpp
    renderer_vulkan/vk_texture_cache.h
    renderer_vulkan/vk_tile_memory.cpp
    renderer_vulkan/vk_tile_memory.h
    renderer_vulkan/vk_texture_cache_base.cpp
    renderer_vulkan/vk_turbo_mode.cpp
    renderer_vulkan/vk_turbo_mode.h
    renderer_vulkan/vk_update_descriptor.cpp
    renderer_vulkan/vk_update_descriptor.h
    shader_cache.cpp
    shader_cache.h
    shader_cache_index.h
    shader_code_scan.h
    simd_x64.h
    shader_memory_writes.h
    shader_environment.cpp
    shader_environment.h
    snapshot_memory_budget.h
    load_progress.h
    native_compile.h
    shader_notify.cpp
    shader_runtime_state.cpp
    shader_runtime_state.h
    stage_translation.cpp
    stage_translation.h
    shader_notify.h
    shader_resources.h
    smaa_area_tex.h
    smaa_search_tex.h
    surface.cpp
    surface.h
    texel_view_key.h
    texture_cache/accelerated_swizzle.cpp
    texture_cache/accelerated_swizzle.h
    texture_cache/decode_bc.cpp
    texture_cache/decode_bc.h
    texture_cache/expand_format.cpp
    texture_cache/expand_format.h
    texture_cache/descriptor_table.h
    texture_cache/formatter.cpp
    texture_cache/formatter.h
    texture_cache/format_lookup_table.cpp
    texture_cache/format_lookup_table.h
    texture_cache/hash.h
    texture_cache/cpu_read_textures.cpp
    texture_cache/cpu_read_textures.h
    texture_cache/image_base.cpp
    texture_cache/image_base.h
    texture_cache/sampler_info.cpp
    texture_cache/image_tiles.cpp
    texture_cache/image_tiles.h
    texture_cache/image_info.cpp
    texture_cache/sampler_info.h
    texture_cache/image_info.h
    texture_cache/mip_levels.h
    texture_cache/image_view_base.cpp
    texture_cache/image_view_base.h
    texture_cache/image_view_info.cpp
    texture_cache/image_view_info.h
    texture_cache/readback_schedule.h
    texture_cache/render_targets.h
    texture_cache/samples_helper.h
    texture_cache/texture_cache.cpp
    texture_cache/texture_cache.h
    texture_cache/texture_cache_base.h
    texture_cache/tracked_page_changes.h
    texture_cache/types.h
    texture_cache/reinterpret_copies.cpp
    texture_cache/reinterpret_copies.h
    texture_cache/tile_blocks.h
    texture_cache/tile_changes.h
    texture_cache/util.cpp
    texture_cache/util.h
    textures/astc.h
    textures/astc.cpp
    textures/bcn.cpp
    textures/bcn.h
    textures/decoders.cpp
    textures/decoders.h
    textures/swizzle_x64.h
    textures/unswizzle_workers.h
    textures/texture.cpp
    textures/texture.h
    textures/workers.cpp
    textures/workers.h
    transform_feedback.cpp
    transform_feedback.h
    upload_order_tracker.h
    video_core.cpp
    video_core.h
    view_cache.h
    watermark.cpp
    watermark.h
    vtg_draw.h
    vulkan_common/vulkan_debug_callback.cpp
    vulkan_common/vulkan_debug_callback.h
    vulkan_common/vulkan_device.cpp
    vulkan_common/spirv_version.h
    vulkan_common/vulkan_device.h
    vulkan_common/moltenvk_workarounds.h
    vulkan_common/vulkan_instance.cpp
    vulkan_common/vulkan_instance.h
    vulkan_common/vulkan_library.cpp
    vulkan_common/vulkan_library.h
    vulkan_common/vulkan_memory_allocator.cpp
    vulkan_common/vulkan_memory_allocator.h
    vulkan_common/physical_devices.h
    vulkan_common/vulkan_surface.cpp
    vulkan_common/vulkan_surface.h
    vulkan_common/vulkan_wrapper.cpp
    vulkan_common/vulkan_wrapper.h
    vulkan_common/nsight_aftermath_tracker.cpp
    vulkan_common/nsight_aftermath_tracker.h
    vulkan_common/vma.cpp
    vulkan_common/vma.h
    vulkan_common/vulkan.h
)

target_include_directories(video_core PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
option(NXEMU_VK_PASS_PROFILE "Build optional Vulkan render pass timing" OFF)
if(NXEMU_VK_PASS_PROFILE)
    target_compile_definitions(video_core PUBLIC NXEMU_VK_PASS_PROFILE=1)
endif()
option(NXEMU_CHECK_LOCK_ORDER "Report the locks that threads take in orders that can block each other" OFF)
target_compile_definitions(video_core PUBLIC
    $<$<OR:$<BOOL:${NXEMU_CHECK_LOCK_ORDER}>,$<CONFIG:Debug>>:NXEMU_CHECK_LOCK_ORDER=1>)
option(NXEMU_DEPENDENCY_TRACKER "Build the tracker that checks the order of GPU accesses (NXEMU_DEP_VERIFY)" OFF)
if(NXEMU_DEPENDENCY_TRACKER)
    target_compile_definitions(video_core PUBLIC NXEMU_DEPENDENCY_TRACKER=1)
endif()
option(NXEMU_COHERENCE_OBSERVER "Build the GPU memory coherency observer (debug counters)" OFF)
if(NXEMU_COHERENCE_OBSERVER)
    target_compile_definitions(video_core PRIVATE NXEMU_COHERENCE_OBSERVER=1)
endif()
target_include_directories(video_core PRIVATE ${CMAKE_SOURCE_DIR}/src/nxemu-video)
if(ANDROID)
    option(NXEMU_ENABLE_ANDROID_ADPF "Enable Android GPU and Vulkan worker performance hints" ON)
endif()
if(ANDROID AND NXEMU_ENABLE_ANDROID_ADPF)
    target_compile_definitions(video_core PRIVATE NXEMU_ENABLE_ANDROID_ADPF=1)
    option(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF "Enable GPU thread performance hints on Android" ON)
    if(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
        target_compile_definitions(video_core PRIVATE NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF=1)
    endif()
endif()
target_link_libraries(video_core PUBLIC common nxemu_core yuzu_common)
target_link_libraries(video_core PRIVATE zstd::zstd ZLIB::ZLIB ooz)
target_link_libraries(video_core PRIVATE ${CMAKE_DL_LIBS})
target_link_libraries(video_core PUBLIC shader_recompiler stb::headers bc_decoder stb_dxt)

if (YUZU_USE_BUNDLED_FFMPEG AND NOT (WIN32 OR ANDROID OR APPLE))
    add_dependencies(video_core ffmpeg-build)
endif()

if(APPLE AND NOT FFmpeg_LIBRARIES)
    if(NOT ARCHITECTURE_arm64)
        message(FATAL_ERROR
            "Bundled macOS FFmpeg libraries are arm64-only. "
            "Build with -DCMAKE_OSX_ARCHITECTURES=arm64, or provide "
            "FFmpeg_INCLUDE_DIR and FFmpeg_LIBRARIES for the target architecture.")
    endif()
    set(_ffmpeg_macos_root "${CMAKE_SOURCE_DIR}/external/ffmpeg/lib/macos-arm64")
    set(_ffmpeg_macos_libs
        "${_ffmpeg_macos_root}/libavfilter.a"
        "${_ffmpeg_macos_root}/libavcodec.a"
        "${_ffmpeg_macos_root}/libswscale.a"
        "${_ffmpeg_macos_root}/libavutil.a"
    )

    foreach(_ffmpeg_lib IN LISTS _ffmpeg_macos_libs)
        if(NOT EXISTS "${_ffmpeg_lib}")
            message(FATAL_ERROR "Missing FFmpeg macOS arm64 library: ${_ffmpeg_lib}")
        endif()
    endforeach()

    set(FFmpeg_INCLUDE_DIR "${CMAKE_SOURCE_DIR}/external/ffmpeg/include")
    set(FFmpeg_LIBRARIES ${_ffmpeg_macos_libs})
endif()

if(WIN32 AND NOT FFmpeg_LIBRARIES)
    if(NOT ARCHITECTURE_x86_64)
        message(FATAL_ERROR
            "Bundled Windows FFmpeg libraries are x64-only. Provide "
            "FFmpeg_INCLUDE_DIR and FFmpeg_LIBRARIES for the target architecture.")
    endif()
    set(_ffmpeg_windows_root "${CMAKE_SOURCE_DIR}/external/ffmpeg/lib/windows-x64")
    set(_ffmpeg_windows_libs "")
    foreach(_ffmpeg_lib avcodec avdevice avfilter avformat avutil swresample swscale)
        if(NOT EXISTS "${_ffmpeg_windows_root}/lib${_ffmpeg_lib}.lib")
            message(FATAL_ERROR "Missing FFmpeg Windows x64 library: lib${_ffmpeg_lib}.lib")
        endif()
        list(APPEND _ffmpeg_windows_libs "${_ffmpeg_windows_root}/lib${_ffmpeg_lib}.lib")
    endforeach()
    set(FFmpeg_INCLUDE_DIR "${CMAKE_SOURCE_DIR}/external/ffmpeg/include")
    set(FFmpeg_LIBRARIES ${_ffmpeg_windows_libs})
endif()

# Static link order: dependents before the libraries they use.
if(NOT FFmpeg_LIBRARIES AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID
   AND (ARCHITECTURE_x86_64 OR ARCHITECTURE_arm64))
    if(ARCHITECTURE_x86_64)
        set(_ffmpeg_linux_arch x64)
    else()
        set(_ffmpeg_linux_arch arm64)
    endif()
    set(_ffmpeg_linux_root "${CMAKE_SOURCE_DIR}/external/ffmpeg/lib/linux-${_ffmpeg_linux_arch}")
    set(_ffmpeg_linux_libs
        "${_ffmpeg_linux_root}/libavfilter.a"
        "${_ffmpeg_linux_root}/libavformat.a"
        "${_ffmpeg_linux_root}/libavcodec.a"
        "${_ffmpeg_linux_root}/libswscale.a"
        "${_ffmpeg_linux_root}/libswresample.a"
        "${_ffmpeg_linux_root}/libavutil.a"
    )
    foreach(_ffmpeg_lib IN LISTS _ffmpeg_linux_libs)
        if(NOT EXISTS "${_ffmpeg_lib}")
            message(FATAL_ERROR "Missing FFmpeg Linux ${_ffmpeg_linux_arch} library: ${_ffmpeg_lib}")
        endif()
    endforeach()
    # The bundled libraries decode through VA-API, so they link libva and libva-drm.
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LIBVA REQUIRED IMPORTED_TARGET libva libva-drm)
    set_source_files_properties(host1x/ffmpeg/ffmpeg.cpp
        PROPERTIES COMPILE_DEFINITIONS LIBVA_FOUND=1)
    set(FFmpeg_INCLUDE_DIR "${CMAKE_SOURCE_DIR}/external/ffmpeg/include")
    set(FFmpeg_LIBRARIES ${_ffmpeg_linux_libs} PkgConfig::LIBVA m Threads::Threads ${CMAKE_DL_LIBS})
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT FFmpeg_LIBRARIES)
    message(FATAL_ERROR
        "No FFmpeg libraries for ${CMAKE_SYSTEM_PROCESSOR}. The bundled Linux libraries are x86-64 "
        "and arm64 only; provide matching FFmpeg_INCLUDE_DIR and FFmpeg_LIBRARIES for this architecture.")
endif()

if(NOT FFmpeg_INCLUDE_DIR)
    set(FFmpeg_INCLUDE_DIR "${CMAKE_SOURCE_DIR}/external/ffmpeg/include")
endif()

if(ANDROID AND NOT FFmpeg_LIBRARIES)
    # Static link order matters. Expected layout: external/ffmpeg/lib/<abi>/lib*.a
    set(_ffmpeg_android_root "${CMAKE_SOURCE_DIR}/external/ffmpeg/lib/${ANDROID_ABI}")
    if(EXISTS "${_ffmpeg_android_root}/libffmpeg.so")
        set(FFmpeg_LIBRARIES "${_ffmpeg_android_root}/libffmpeg.so")
    else()
        set(_ffmpeg_android_names
            libavfilter libavcodec libswscale libswresample libavutil)
        set(_ffmpeg_android_ok TRUE)
        foreach(_n IN LISTS _ffmpeg_android_names)
            if(NOT EXISTS "${_ffmpeg_android_root}/${_n}.a")
                set(_ffmpeg_android_ok FALSE)
                break()
            endif()
        endforeach()
        if(_ffmpeg_android_ok)
            set(_ffmpeg_android_libs "")
            foreach(_n IN LISTS _ffmpeg_android_names)
                list(APPEND _ffmpeg_android_libs "${_ffmpeg_android_root}/${_n}.a")
            endforeach()
            set(FFmpeg_LIBRARIES "${_ffmpeg_android_libs}")
        else()
            message(FATAL_ERROR
                "Missing FFmpeg libraries in ${_ffmpeg_android_root} "
                "(need libffmpeg.so or static: ${_ffmpeg_android_names}.a). "
                "Cross-compile for ${ANDROID_ABI}, install them there, "
                "or pass -DFFmpeg_LIBRARIES=... at configure time.")
        endif()
    endif()
endif()

# SYSTEM: the FFmpeg headers do not pass the conversion checks below.
add_library(nxemu_ffmpeg INTERFACE)
target_include_directories(nxemu_ffmpeg SYSTEM INTERFACE ${FFmpeg_INCLUDE_DIR})
target_link_libraries(nxemu_ffmpeg INTERFACE ${FFmpeg_LIBRARIES})
target_link_libraries(video_core PRIVATE nxemu_ffmpeg)
if(ANDROID AND NXEMU_ENABLE_ANDROID_MEDIACODEC)
    target_compile_definitions(video_core PRIVATE NXEMU_ENABLE_ANDROID_MEDIACODEC=1)
endif()
if(APPLE)
    foreach(framework CoreFoundation CoreMedia CoreVideo VideoToolbox)
        find_library(NXEMU_${framework}_FRAMEWORK ${framework} REQUIRED)
        target_link_libraries(nxemu_ffmpeg INTERFACE ${NXEMU_${framework}_FRAMEWORK})
    endforeach()
endif()
target_link_options(nxemu_ffmpeg INTERFACE ${FFmpeg_LDFLAGS})

add_dependencies(video_core host_shaders)
target_include_directories(video_core PRIVATE ${HOST_SHADERS_INCLUDE})
target_link_libraries(video_core PRIVATE sirit Vulkan::Headers Vulkan::UtilityHeaders GPUOpen::VulkanMemoryAllocator)

if (ENABLE_NSIGHT_AFTERMATH)
    if (NOT DEFINED ENV{NSIGHT_AFTERMATH_SDK})
        message(FATAL_ERROR "Environment variable NSIGHT_AFTERMATH_SDK has to be provided")
    endif()
    if (NOT WIN32)
        message(FATAL_ERROR "Nsight Aftermath doesn't support non-Windows platforms")
    endif()
    target_compile_definitions(video_core PRIVATE HAS_NSIGHT_AFTERMATH)
    target_include_directories(video_core PRIVATE "$ENV{NSIGHT_AFTERMATH_SDK}/include")
endif()

if (APPLE)
    target_sources(video_core PRIVATE
        metal_common/metal_device.cpp
        metal_common/metal_device.h
        metal_common/metal_impl.cpp
        metal_common/metal_memory_allocator.cpp
        metal_common/metal_memory_allocator.h
        metal_common/metal_wrapper.h
        renderer_metal/fixed_pipeline_state.cpp
        renderer_metal/fixed_pipeline_state.h
        renderer_metal/ir_to_mtl.cpp
        renderer_metal/ir_to_mtl.h
        renderer_metal/maxwell_to_mtl.cpp
        renderer_metal/maxwell_to_mtl.h
        renderer_metal/mtl_argument_buffer.cpp
        renderer_metal/mtl_argument_buffer.h
        renderer_metal/mtl_blit_image.cpp
        renderer_metal/mtl_blit_image.h
        renderer_metal/mtl_blit_screen.cpp
        renderer_metal/mtl_blit_screen.h
        renderer_metal/mtl_buffer_cache.cpp
        renderer_metal/mtl_buffer_cache.h
        renderer_metal/mtl_buffer_cache_base.cpp
        renderer_metal/mtl_compute_pipeline.cpp
        renderer_metal/mtl_compute_pipeline.h
        renderer_metal/mtl_display_bridge.cpp
        renderer_metal/mtl_display_bridge.h
        renderer_metal/mtl_draw.cpp
        renderer_metal/mtl_draw_resources.cpp
        renderer_metal/mtl_draw_state.cpp
        renderer_metal/mtl_draw_state.h
        renderer_metal/mtl_draw_verify.cpp
        renderer_metal/mtl_draw_verify.h
        renderer_metal/mtl_encoder.h
        renderer_metal/mtl_fence_manager.h
        renderer_metal/mtl_geometry_emulation.cpp
        renderer_metal/mtl_graphics_pipeline.cpp
        renderer_metal/mtl_graphics_pipeline.h
        renderer_metal/mtl_index_pass.cpp
        renderer_metal/mtl_index_pass.h
        renderer_metal/mtl_query_cache.cpp
        renderer_metal/mtl_query_cache.h
        renderer_metal/mtl_master_semaphore.cpp
        renderer_metal/mtl_master_semaphore.h
        renderer_metal/mtl_pipeline_cache.cpp
        renderer_metal/mtl_pipeline_cache.h
        renderer_metal/mtl_rasterizer.cpp
        renderer_metal/mtl_rasterizer.h
        renderer_metal/mtl_render_pass_state.cpp
        renderer_metal/mtl_render_pass_state.h
        renderer_metal/mtl_scheduler.cpp
        renderer_metal/mtl_scheduler.h
        renderer_metal/mtl_shader_bindings.h
        renderer_metal/mtl_shader_source.h
        renderer_metal/mtl_shader_util.cpp
        renderer_metal/mtl_shader_util.h
        renderer_metal/mtl_staging_buffer_pool.cpp
        renderer_metal/mtl_staging_buffer_pool.h
        renderer_metal/mtl_texture_cache.cpp
        renderer_metal/mtl_texture_cache.h
        renderer_metal/mtl_texture_cache_base.cpp
        renderer_metal/mtl_tile_memory.cpp
        renderer_metal/mtl_tile_memory.h
        renderer_metal/mtl_transform_feedback.cpp
        renderer_metal/mtl_transform_feedback.h
        renderer_metal/renderer_metal.cpp
        renderer_metal/renderer_metal.h
        renderer_metal/texel_view_cache.h
    )
    target_compile_definitions(video_core PUBLIC HAS_METAL)
    target_link_libraries(video_core PUBLIC Apple::MetalCpp)
    target_link_libraries(video_core PRIVATE spirv-cross-core spirv-cross-glsl spirv-cross-msl)
    foreach(framework Metal QuartzCore Foundation CoreGraphics)
        find_library(NXEMU_${framework}_FRAMEWORK ${framework} REQUIRED)
        target_link_libraries(video_core PRIVATE ${NXEMU_${framework}_FRAMEWORK})
    endforeach()
    # metal-cpp calls into the Objective-C runtime directly
    set_source_files_properties(metal_common/metal_impl.cpp PROPERTIES COMPILE_OPTIONS "-fno-objc-arc")
endif()

if (MSVC)
    target_compile_options(video_core PRIVATE
        /we4242 # 'identifier': conversion from 'type1' to 'type2', possible loss of data
        /we4244 # 'conversion': conversion from 'type1' to 'type2', possible loss of data
    )
else()
    if (APPLE)
        # error: declaration shadows a typedef in 'interval_base_set<SubType, DomainT, Compare, Interval, Alloc>'
        # error: implicit conversion loses integer precision: 'int' to 'boost::icl::bound_type' (aka 'unsigned char')
        target_compile_options(video_core PRIVATE -Wno-shadow -Wno-unused-local-typedef)
    else()
        target_compile_options(video_core PRIVATE -Werror=conversion)
    endif()

    target_compile_options(video_core PRIVATE
        -Wno-sign-conversion
        -Wno-implicit-int-conversion
    )

    # xbyak / oaknut
    set_source_files_properties(macro/macro_jit_x64.cpp PROPERTIES COMPILE_OPTIONS "-Wno-conversion;-Wno-shadow")
    set_source_files_properties(macro/macro_jit_arm64.cpp PROPERTIES COMPILE_OPTIONS "-Wno-conversion;-Wno-shadow")

    # VMA
    set_source_files_properties(vulkan_common/vma.cpp PROPERTIES COMPILE_OPTIONS "-Wno-conversion;-Wno-unused-variable;-Wno-unused-parameter;-Wno-missing-field-initializers")
endif()

if (ARCHITECTURE_x86_64)
    target_sources(video_core PRIVATE
        macro/macro_jit_x64.cpp
        macro/macro_jit_x64.h
        macro/xbyak_abi.h
        macro/xbyak_util.h
    )
    target_link_libraries(video_core PUBLIC xbyak::xbyak)
elseif (ARCHITECTURE_arm64)
    target_sources(video_core PRIVATE
        macro/macro_jit_arm64.cpp
        macro/macro_jit_arm64.h
    )
    if (TARGET merry::oaknut)
        target_link_libraries(video_core PRIVATE merry::oaknut)
    elseif (TARGET oaknut)
        target_link_libraries(video_core PRIVATE oaknut)
    else()
        target_include_directories(video_core PRIVATE ${CMAKE_SOURCE_DIR}/external/oaknut/include)
    endif()
endif()

if (YUZU_USE_PRECOMPILED_HEADERS)
    target_precompile_headers(video_core PRIVATE precompiled_headers.h)
endif()

if (YUZU_ENABLE_LTO)
  set_property(TARGET video_core PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()

if (ANDROID AND ARCHITECTURE_arm64)
    target_link_libraries(video_core PRIVATE adrenotools)
endif()

if(ANDROID)
    target_link_libraries(video_core PRIVATE log android mediandk z)
endif()

create_target_directory_groups(video_core)

if (NXEMU_ENABLE_INTEL_CMAA2)
    target_sources(video_core PRIVATE
        renderer_vulkan/present/intel_cmaa2.cpp
        renderer_vulkan/present/intel_cmaa2.h)
endif()
