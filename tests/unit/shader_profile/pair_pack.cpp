// SPDX-License-Identifier: GPL-2.0-or-later
// nxshader_tool pairs: writes every program set of a game (shader_profile_static.h) as a profile, to
// compare it with recorded ones. The emulator finds the same sets itself when a game first starts.
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include "common/json.h"
#include "yuzu_video_core/shader_profile_codec.h"
#include "yuzu_video_core/shader_profile_compact.h"
#include "yuzu_video_core/shader_profile_discovery.h"
#include "yuzu_video_core/shader_profile_export.h"
#include "yuzu_video_core/shader_profile_static.h"

using namespace VideoCommon;
namespace fs = std::filesystem;

// pairs <game folder> <base> <update|-> <title> <identity.nxshader> <output.nxshader>
// identity: any profile of this version of the game; only which files and versions it names are used.
// "-": the sets are only counted, and nothing is written.
int PairPack(int argc, char** argv) {
    if (argc != 8) throw std::runtime_error("pairs <game folder> <base> <update|-> <title> <identity> <output>");
    auto phase = [last = std::chrono::steady_clock::now()](const char* what) mutable {
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        std::cout << "phase " << what << ": " << std::chrono::duration<double>(now - last).count() << " s\n";
        last = now;
    };
    ShaderProfile::ExportOptions options;
    options.game_root = fs::u8path(argv[2]);
    options.base = argv[3];
    if (std::string_view(argv[4]) != "-") options.update = argv[4];
    options.title_id = std::stoull(argv[5], nullptr, 16);
    const bool count_only = std::string_view(argv[6]) == "-";
    JsonValue profile(JsonValueType::Object);
    if (!count_only) {
        std::ifstream in(fs::u8path(argv[6]), std::ios::binary);
        if (!in) throw std::runtime_error("cannot open the identity profile");
        const std::string identity{std::istreambuf_iterator<char>(in), {}};
        profile = ShaderProfile::DecodeCompact(ShaderProfile::Unpack(identity), options.title_id);
    }
    profile["recipes"] = JsonValue(JsonValueType::Array);
    profile["environments"] = JsonValue(JsonValueType::Object);
    profile["shaders"] = JsonValue(JsonValueType::Object);

    const ShaderProfile::HarvestReport harvest = ShaderProfile::HarvestPrograms(options);
    phase("find programs");
    std::cout << "harvest: " << harvest.programs.size() << " programs, " << harvest.groups.size() << " program sets\n";

    const ShaderProfile::StaticPipelines found = ShaderProfile::MakeStaticPipelines(harvest);
    phase("read programs");
    if (count_only) {
        std::cout << "sets: " << found.pipelines.size() << ", " << found.matched << " of them matched, for " << found.shaders.size() << " programs\n";
        for (const auto& [what, count] : found.left_out) std::cout << "  " << count << "  " << what << '\n';
        return 0;
    }
    std::map<std::string, std::string> codes;
    for (const auto& [key, shader] : found.shaders) {
        profile["environments"]["synthetic:" + key] = shader.environment;
        profile["shaders"][key]["size"] = static_cast<uint32_t>(shader.code->size());
        profile["shaders"][key]["references"] = JsonValue(JsonValueType::Array);
        if (const JsonValue& locator = harvest.programs.at(key).locator; !locator.isNull()) profile["shaders"][key]["references"].Append(locator);
        codes.emplace(key, *shader.code);
    }
    const auto zeros = [](int count) {
        JsonValue array(JsonValueType::Array);
        for (int i = 0; i < count; ++i) array.Append(JsonValue(0U));
        return array;
    };
    size_t compute{};
    for (const ShaderProfile::StaticPipeline& pipeline : found.pipelines) {
        JsonValue recipe;
        recipe["synthetic"] = true;
        recipe["environments"] = JsonValue(JsonValueType::Array);
        for (const std::string& key : pipeline.programs) recipe["environments"].Append(JsonValue("synthetic:" + key));
        if (pipeline.compute) {
            recipe["kind"] = "compute";
            recipe["shader_hash"] = JsonValue(std::to_string(pipeline.shader_hashes[0]));
            recipe["shared_memory_size"] = pipeline.shared_memory_size;
            recipe["workgroup_size"] = JsonValue(JsonValueType::Array);
            for (const uint32_t size : pipeline.workgroup_size) recipe["workgroup_size"].Append(JsonValue(size));
            recipe["texture_table_size"] = 0U;
            recipe["cbuf_sizes"] = zeros(8);
            ++compute;
        } else {
            recipe["kind"] = "graphics";
            recipe["shader_hashes"] = JsonValue(JsonValueType::Array);
            for (const uint64_t hash : pipeline.shader_hashes) recipe["shader_hashes"].Append(hash ? JsonValue(std::to_string(hash)) : JsonValue(0U));
            recipe["guest_words"] = JsonValue(JsonValueType::Array);
            for (const uint32_t word : pipeline.guest_words) recipe["guest_words"].Append(JsonValue(word));
            recipe["texture_pool"] = zeros(2);
            recipe["cbuf_sizes"] = JsonValue(JsonValueType::Array);
            for (int stage = 0; stage < 5; ++stage) recipe["cbuf_sizes"].Append(zeros(18));
        }
        profile["recipes"].Append(std::move(recipe));
    }
    std::cout << "recipes: " << found.pipelines.size() - compute << " graphics and " << compute << " compute for " << codes.size() << " programs\n";
    for (const auto& [what, count] : found.left_out) std::cout << "  " << count << "  " << what << '\n';

    phase("write recipes");
    ShaderProfile::ExportReport report;
    ShaderProfile::Discover(options, profile, codes, report);
    phase("locate in files");
    size_t unlocated{};
    for (const auto& [key, code] : codes) unlocated += profile["shaders"][key]["references"].empty();
    std::cout << "programs located: " << codes.size() - unlocated << " of " << codes.size() << '\n';
    ShaderProfile::CanonicalizeEnvironments(profile);
    const std::string bytes = ShaderProfile::PackCompact(profile, 19);
    ShaderProfile::Publish(fs::u8path(argv[7]), bytes);
    phase("compress and write");
    const ShaderProfile::ProfileInspection written = ShaderProfile::InspectCompact(ShaderProfile::Unpack(bytes), options.title_id);
    std::cout << "written: " << written.graphics << " graphics and " << written.compute << " compute recipes (" << written.synthetic << " synthetic), " << written.programs << " programs, "
              << written.environments << " environments, " << bytes.size() << " bytes\n";
    return 0;
}
