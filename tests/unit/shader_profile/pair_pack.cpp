// SPDX-License-Identifier: GPL-2.0-or-later
// nxshader_tool pairs: writes every program set of a game (shader_profile_static.h) as a profile. The
// emulator finds the same sets itself when a game first starts; with this file it does not search.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include "common/json.h"
#include "yuzu_video_core/shader_profile_codec.h"
#include "yuzu_video_core/shader_profile_compact.h"
#include "yuzu_video_core/shader_profile_discovery.h"
#include "yuzu_video_core/shader_profile_export.h"
#include "yuzu_video_core/shader_profile_hash.h"
#include "yuzu_video_core/shader_profile_static.h"

using namespace VideoCommon;
namespace fs = std::filesystem;

namespace {
struct Version {
    JsonValue profile{JsonValueType::Object};
    ShaderProfile::ExportOptions options;
    ShaderProfile::StaticPipelines found;
    size_t unlocated{};
};
void Phase(const char* what) {
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    std::cout << "phase " << what << ": " << std::chrono::duration<double>(now - last).count() << " s\n";
    last = now;
}
// Fills the profile of one version with all the program sets of its files.
void Search(Version& version, bool count_only) {
    auto& [profile, options, found, unlocated] = version;
    profile["recipes"] = JsonValue(JsonValueType::Array);
    profile["environments"] = JsonValue(JsonValueType::Object);
    profile["shaders"] = JsonValue(JsonValueType::Object);

    const ShaderProfile::HarvestReport harvest = ShaderProfile::HarvestPrograms(options);
    Phase("find programs");
    std::cout << "harvest: " << harvest.programs.size() << " programs, " << harvest.groups.size() << " program sets\n";
    for (size_t i = 0; i < std::min<size_t>(harvest.errors.size(), 3); ++i) std::cout << "  unread (" << harvest.errors.size() << "): " << harvest.errors[i] << '\n';
    // A file only says where a program lies in the game files: count the ones that have such a place.
    std::map<std::string, size_t> places;
    for (const auto& [key, program] : harvest.programs)
        ++places["switch " + std::to_string(program.platform) + ", " + (program.locator.isNull() ? "no place in the files" : program.locator["encoding"].asString())];
    for (const auto& [what, count] : places) std::cout << "  " << count << "  " << what << '\n';

    found = ShaderProfile::MakeStaticPipelines(harvest);
    Phase("read programs");
    std::cout << "sets: " << found.pipelines.size() << ", " << found.matched << " of them matched, for " << found.shaders.size() << " programs\n";
    if (count_only) {
        for (const auto& [what, count] : found.left_out) std::cout << "  " << count << "  " << what << '\n';
        return;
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
        recipe["likelihood"][options.context] = pipeline.unlikely ? 2U : pipeline.matched ? 1U : 0U;
        profile["recipes"].Append(std::move(recipe));
    }
    std::cout << "recipes: " << found.pipelines.size() - compute << " graphics and " << compute << " compute for " << codes.size() << " programs\n";
    for (const auto& [what, count] : found.left_out) std::cout << "  " << count << "  " << what << '\n';

    // Programs with no place of their own: the file of the game to search for them.
    size_t in_files{};
    std::set<std::string> files;
    for (const auto& [key, code] : codes) {
        JsonValue& references = profile["shaders"][key]["references"];
        if (!references.empty()) continue;
        JsonValue locator;
        locator["encoding"] = "game-file";
        locator["file"] = ShaderProfile::OriginFile(harvest.programs.at(key).origin);
        locator["offset"] = 0U;
        locator["size"] = static_cast<uint32_t>(code.size());
        files.insert(locator["file"].asString());
        references.Append(locator);
        ++in_files;
    }
    uint64_t code_bytes{};
    for (const auto& [key, code] : codes) code_bytes += code.size();
    std::cout << "code: " << (code_bytes >> 20) << " MiB\n";
    std::cout << "searched: " << in_files << " programs in " << files.size() << " files of the game\n";
    Phase("write recipes");
    ShaderProfile::ExportReport report;
    ShaderProfile::Discover(options, profile, codes, report);
    Phase("locate in files");
    for (const auto& [key, code] : codes) unlocated += profile["shaders"][key]["references"].empty();
    std::cout << "programs located: " << codes.size() - unlocated << " of " << codes.size() << '\n';
    ShaderProfile::CanonicalizeEnvironments(profile);
}
// As the game's start reads it: the very same recipes; in the very same order too for the version merged first.
bool SameAsSearch(const std::string& payload, const Version& version, bool ordered) {
    size_t likely[2]{};
    const auto start = std::chrono::steady_clock::now();
    const auto read = ShaderProfile::OrderRecipes(ShaderProfile::ReadSearched(payload, ShaderProfile::OpenGameContents(version.options), version.options.title_id, {.context = version.options.context},
                                                                             ShaderProfile::SearchMethod), {}, &likely[0]);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    const auto searched = ShaderProfile::OrderRecipes(ShaderProfile::StaticRecipes(version.found), {}, &likely[1]);
    // What a recipe is made of, and which of the foreground or the background it is in.
    const auto keys = [&](const std::vector<ShaderProfile::Recipe>& recipes, size_t foreground) {
        std::vector<std::string> result;
        for (size_t i = 0; i < recipes.size(); ++i) {
            const ShaderProfile::Recipe& r = recipes[i];
            std::string key{static_cast<char>(r.compute), static_cast<char>(i < foreground)};
            const auto add = [&key](const auto& values) { key.append(reinterpret_cast<const char*>(std::data(values)), std::size(values) * sizeof(*std::data(values))); };
            add(r.shader_hashes);
            add(r.guest_words);
            for (const auto& sizes : r.cbuf_sizes) add(sizes);
            add(r.workgroup_size);
            key += std::to_string(r.shared_memory_size);
            for (const auto& environment : r.environments) {
                const std::string bytes = environment.String();
                key += '/' + std::to_string(bytes.size()) + ':' + bytes;
            }
            result.push_back(ShaderProfile::ResourceSha256(key));
        }
        return result;
    };
    auto a = keys(read, likely[0]), b = keys(searched, likely[1]);
    if (!ordered) std::ranges::sort(a), std::ranges::sort(b);
    size_t different = a.size() > b.size() ? a.size() - b.size() : b.size() - a.size();
    for (size_t i = 0; i < std::min(a.size(), b.size()); ++i) different += a[i] != b[i];
    std::cout << "CHECK: " << read.size() << " recipes read back in " << seconds << " s, " << different << " differ from the search\n";
    return different == 0;
}
} // namespace

// pairs <game folder> <base> <update|-> <title> <identity.nxshader> <output.nxshader>
// identity: any profile of this version of the game; only which files and versions it names are used.
// new:auto:<base version>/<update version>/<name of the game>: no profile is needed, and the file
// holds the updated game and the base alone. "-": the sets are only counted, and nothing is written.
int PairPack(int argc, char** argv) {
    if (argc != 8) throw std::runtime_error("pairs <game folder> <base> <update|-> <title> <identity> <output>");
    Version main;
    auto& [profile, options, found, unlocated] = main;
    options.game_root = fs::u8path(argv[2]);
    options.base = argv[3];
    if (std::string_view(argv[4]) != "-") options.update = argv[4];
    options.title_id = std::stoull(argv[5], nullptr, 16);
    options.program_only = true;
    const bool count_only = std::string_view(argv[6]) == "-";
    if (const std::string_view identity = argv[6]; identity.starts_with("new:")) {
        // new:<context>:<versions> names the version itself, 64 hexadecimal digits.
        const bool automatic = identity.starts_with("new:auto:");
        options.context = automatic ? ShaderProfile::SourceContext(options) : std::string(identity.substr(4, 64));
        if (options.context.empty()) throw std::runtime_error("the base or the update is not this game");
        std::cout << "context " << options.context << '\n';
        std::array<std::string, 3> texts;
        std::string_view rest = identity.substr(std::min<size_t>(automatic ? 9 : 69, identity.size()));
        for (size_t i = 0; i < texts.size(); ++i) {
            const size_t end = i + 1 < texts.size() ? rest.find('/') : std::string_view::npos;
            texts[i] = rest.substr(0, end);
            rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end + 1);
        }
        // A command line does not carry every name: @<file> gives the file that holds it.
        if (texts[2].starts_with('@')) {
            std::ifstream in(fs::u8path(texts[2].substr(1)), std::ios::binary);
            texts[2].assign(std::istreambuf_iterator<char>(in), {});
        }
        profile["format"] = "nxshader";
        profile["version"] = 2U;
        profile["guest_state_version"] = 1U;
        char title[17];
        std::snprintf(title, sizeof(title), "%016llx", static_cast<unsigned long long>(options.title_id));
        profile["title_id"] = title;
        profile["content_label"] = texts[2];
        profile["revision"] = "";
        profile["note"] = "Found in the game files, not recorded in play";
        profile["source_context"] = options.context;
        profile["versions"] = JsonValue(JsonValueType::Object);
        profile["versions"][options.context]["base"] = texts[0];
        profile["versions"][options.context]["update"] = texts[1];
        profile["unresolved_recipes"] = JsonValue(JsonValueType::Array);
    } else if (!count_only) {
        std::ifstream in(fs::u8path(argv[6]), std::ios::binary);
        if (!in) throw std::runtime_error("cannot open the identity profile");
        const std::string identity{std::istreambuf_iterator<char>(in), {}};
        profile = ShaderProfile::DecodeCompact(ShaderProfile::Unpack(identity), options.title_id);
    }
    Search(main, count_only);
    if (count_only) return 0;
    // The game without its update, for who has not installed it: the same file serves both.
    Version base;
    bool both = !options.update.empty() && std::string_view(argv[6]).starts_with("new:auto:");
    if (both) {
        base.options = options;
        base.options.update.clear();
        base.options.context = ShaderProfile::SourceContext(base.options);
        if (base.options.context.empty()) throw std::runtime_error("the base is not this game");
        std::cout << "base alone, context " << base.options.context << '\n';
        for (const char* field : {"format", "version", "guest_state_version", "title_id", "content_label", "revision", "note", "unresolved_recipes"}) base.profile[field] = profile[field];
        base.profile["source_context"] = base.options.context;
        base.profile["versions"][base.options.context]["base"] = profile["versions"][options.context]["base"];
        base.profile["versions"][base.options.context]["update"] = "";
        try {
            Search(base, false);
        } catch (const std::exception& error) {
            // Such as a dump whose base program is still encrypted: only its update runs.
            std::cout << "BASE ALONE LEFT OUT: " << error.what() << '\n';
            both = false;
        }
        // The updated game first: its recipes keep their order.
        if (both) {
            ShaderProfile::MergeProfiles(profile, base.profile);
            profile = base.profile;
            profile["source_context"] = options.context;
            Phase("merge both versions");
        }
    }
    if (both) unlocated += base.unlocated;
    // Only a complete result may replace the search.
    if (!unlocated) profile["search_method"] = ShaderProfile::SearchMethod;
    const auto bytes = ShaderProfile::PackCompact(profile, 19);
    ShaderProfile::Publish(fs::u8path(argv[7]), bytes);
    Phase("compress and write");
    const auto written = ShaderProfile::InspectCompact(ShaderProfile::Unpack(bytes), options.title_id);
    std::cout << "written: " << written.graphics << " graphics and " << written.compute << " compute recipes (" << written.synthetic << " synthetic), " << written.programs << " programs, "
              << written.environments << " environments, " << bytes.size() << " bytes\n";
    if (unlocated) {
        std::cout << "INCOMPLETE: this file does not replace the search\n";
        return 0;
    }
    const std::string payload = ShaderProfile::Unpack(bytes);
    bool same = SameAsSearch(payload, main, true);
    if (both) same &= SameAsSearch(payload, base, false);
    return same ? 0 : 1;
}
