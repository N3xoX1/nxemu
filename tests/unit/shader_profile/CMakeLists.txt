# Exercise the production codec, cache and import/export implementation without a GPU
# or emulator session. Executables provide their own minimal renderer/logging stubs.
add_library(nxemu_shader_profile_test_sources STATIC
    "${CMAKE_SOURCE_DIR}/src/common/cityhash.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/pipeline_cache_store.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_codec.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_export.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_discovery.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_harvest.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_unity.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_unreal.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_archives.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_lzma.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_game_search.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_pairs.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_parallel.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_compact.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_guest_state.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/texture_cache/format_lookup_table.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_nx.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/guest_pipeline_registers.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/guest_pipeline_state.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/surface.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/ir/maxwell_lowering.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/ir/state_changes.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/transform_feedback.cpp"
    "${CMAKE_SOURCE_DIR}/src/common/sha256.cpp"
    "${CMAKE_SOURCE_DIR}/src/common/dynamic_library.cpp"
    "${CMAKE_SOURCE_DIR}/src/common/json.cpp"
    "${CMAKE_SOURCE_DIR}/src/common/std_string.cpp"
    "${CMAKE_SOURCE_DIR}/src/common/platform.cpp"
)
target_include_directories(nxemu_shader_profile_test_sources PUBLIC
    "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/src/nxemu-video"
    "${CMAKE_SOURCE_DIR}/external/boost" "${CMAKE_SOURCE_DIR}/external/fmt/include"
    "${CMAKE_SOURCE_DIR}/external/vulkan-headers/include")
target_compile_features(nxemu_shader_profile_test_sources PUBLIC cxx_std_20)
target_compile_definitions(nxemu_shader_profile_test_sources PUBLIC
    NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(nxemu_shader_profile_test_sources PUBLIC fmt::fmt Threads::Threads
    PRIVATE zstd::zstd ZLIB::ZLIB ooz ${CMAKE_DL_LIBS})
if(MSVC)
    target_compile_options(nxemu_shader_profile_test_sources PUBLIC /utf-8 /EHsc)
endif()

add_custom_target(test_shader_profile)
add_dependencies(nxemu_unit_tests test_shader_profile)
function(nxemu_shader_profile_test name)
    set(target "test_shader_profile_${name}")
    add_executable(${target} "${name}.cpp")
    target_link_libraries(${target} PRIVATE nxemu_shader_profile_test_sources)
    add_test(NAME ${target} COMMAND ${target} ${ARGN})
    set_tests_properties(${target} PROPERTIES LABELS "unit;shader_profile" TIMEOUT 120)
    add_dependencies(test_shader_profile ${target})
endfunction()

nxemu_shader_profile_test(cache_store "${CMAKE_CURRENT_BINARY_DIR}/regression.nxc")
nxemu_shader_profile_test(candidate_warmup_budget)
nxemu_shader_profile_test(cross_version_reuse)
nxemu_shader_profile_test(driver_cache_probe)
nxemu_shader_profile_test(guest_pipeline_state)
nxemu_shader_profile_test(profile_codec_regression)
nxemu_shader_profile_test(engine_archives)
nxemu_shader_profile_test(program_harvest)
nxemu_shader_profile_test(profile_hash)
nxemu_shader_profile_test(profile_merge)
nxemu_shader_profile_test(profile_metrics)
nxemu_shader_profile_test(profile_search)
nxemu_shader_profile_test(progressive_warmup_policy)
nxemu_shader_profile_test(quarantine_runtime "${CMAKE_CURRENT_BINARY_DIR}/runtime-report.json")
nxemu_shader_profile_test(recipe_journal "${CMAKE_CURRENT_BINARY_DIR}/regression.nxr")
nxemu_shader_profile_test(recorded_sources "${CMAKE_CURRENT_BINARY_DIR}/recorded-sources-fixture")
nxemu_shader_profile_test(recorder_hash_identity "${CMAKE_CURRENT_BINARY_DIR}/recorder-hash-identity.nxr")
nxemu_shader_profile_test(recorder_replay "${CMAKE_CURRENT_BINARY_DIR}/recorder-replay-")
nxemu_shader_profile_test(startup_variants)
nxemu_shader_profile_test(synthetic_budget)
nxemu_shader_profile_test(synthetic_check)
nxemu_shader_profile_test(synthetic_robustness)
# Builds zstd frames and dictionaries of its own.
target_link_libraries(test_shader_profile_synthetic_robustness PRIVATE zstd::zstd)
target_link_libraries(test_shader_profile_program_harvest PRIVATE zstd::zstd ZLIB::ZLIB)
target_link_libraries(test_shader_profile_engine_archives PRIVATE ooz zstd::zstd)

# The first start of a game, with its loading screen.
nxemu_shader_profile_test(first_start "${CMAKE_CURRENT_BINARY_DIR}/first-start")
target_sources(test_shader_profile_first_start PRIVATE
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_prebuild.cpp"
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_static.cpp")
target_link_libraries(test_shader_profile_first_start PRIVATE shader_recompiler)

nxemu_shader_profile_test(alpha_legacy_export "${CMAKE_CURRENT_BINARY_DIR}/alpha-legacy.json")
# A directory of its own: it removes the version indexes next to its store.
nxemu_shader_profile_test(lot8_resilience "${CMAKE_CURRENT_BINARY_DIR}/lot8-resilience/store.nxc")
target_link_libraries(test_shader_profile_lot8_resilience PRIVATE shader_recompiler)

foreach(target test_shader_profile_guest_pipeline_state test_shader_profile_alpha_legacy_export
        test_shader_profile_cache_store test_shader_profile_progressive_warmup_policy
        test_shader_profile_lot8_resilience)
    add_dependencies(nxemu_linux_unit_tests ${target})
    set_property(TEST ${target} APPEND PROPERTY LABELS linux_ci)
endforeach()

# Offline export, conversion and inspection of NXShader files; not a test.
add_executable(nxshader_tool nxshader_tool.cpp base_pack.cpp pair_pack.cpp bfres_layouts.cpp
    "${CMAKE_SOURCE_DIR}/src/yuzu_video_core/shader_profile_static.cpp")
target_link_libraries(nxshader_tool PRIVATE nxemu_shader_profile_test_sources shader_recompiler)

# Source sharing and lifetime are independent of the Metal runtime.
add_executable(test_metal_source metal_source.cpp)
target_include_directories(test_metal_source PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_metal_source PRIVATE common Threads::Threads)
nxemu_unit_test(test_metal_source LINUX)
