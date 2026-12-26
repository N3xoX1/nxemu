// SPDX-License-Identifier: GPL-2.0-or-later
// nxshader_tool basepack: a base shader pack for a game that keeps its shaders in Nintendo's formats.
// It holds a short recorded session and synthetic recipes for the program sets the game's files hold
// that the session never drew: each set gets the states most used with its programs in the session,
// most likely first (SyntheticSetBudget). A program the session never ran gets an environment made by
// translating it against the game files: its own constants, made-up texture handles (a draw re-reads
// them), and what the session shows of the whole game (texture bank, viewport, usual texture type).
// The first draw of a synthetic pipeline checks it, so a wrong guess costs one compile.
#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "bfres_layouts.h"
#include "common/json.h"
#include "yuzu_shader_recompiler/frontend/maxwell/control_flow.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate_program.h"
#include "yuzu_shader_recompiler/object_pool.h"
#include "yuzu_video_core/shader_profile_codec.h"
#include "yuzu_video_core/shader_profile_compact.h"
#include "yuzu_video_core/shader_profile_discovery.h"
#include "yuzu_video_core/shader_profile_export.h"
#include "yuzu_video_core/shader_profile_harvest.h"
#include "yuzu_video_core/shader_profile_program.h"
#include "yuzu_video_core/renderer_vulkan/fixed_pipeline_state.h"

using namespace VideoCommon;
namespace fs = std::filesystem;

namespace {
uint64_t Num(const JsonValue& n) {
    return n.isString() ? std::stoull(n.asString()) : n.asUInt64();
}
std::string Read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open " + path.string());
    return {(std::istreambuf_iterator<char>(in)), {}};
}
template <class T>
T Mode(const std::map<T, size_t>& counts, T fallback) {
    T best = fallback;
    size_t most = 0;
    for (const auto& [value, count] : counts)
        if (count > most) { best = value; most = count; }
    return best;
}

} // namespace

// basepack <game folder> <base> <update|-> <title> <session.nxshader> <output.nxshader>
int BasePack(int argc, char** argv) {
    if (argc != 8) throw std::runtime_error("basepack <game folder> <base> <update|-> <title> <session> <output>");
    ShaderProfile::ExportOptions options;
    options.game_root = fs::u8path(argv[2]);
    options.base = argv[3];
    if (std::string_view(argv[4]) != "-") options.update = argv[4];
    options.title_id = std::stoull(argv[5], nullptr, 16);
    // States written per program set, and per model layout.
    constexpr size_t per_set = 4, model_states = 2;
    auto profile = ShaderProfile::DecodeCompact(ShaderProfile::Unpack(Read(fs::u8path(argv[6]))), options.title_id);
    // The model files are read as the harvest walks the game: their vertex layouts by program set.
    BfresLayouts::Collector models;
    const auto harvest = ShaderProfile::HarvestPrograms(options, [&](std::string_view data, const std::string& origin) { models.Add(data, origin); });
    const auto layouts = models.Finish();
    size_t layout_count{};
    for (const auto& [set, list] : layouts) layout_count += list.size();
    std::cout << "models: " << layouts.size() << " program sets with " << layout_count << " vertex layouts\n";
    for (const auto& [what, count] : models.stats) std::cout << "  " << count << "  " << what << '\n';

    // What the session shows: the programs, their environments and states, and facts of the whole game.
    const auto& envs = profile["environments"];
    std::map<std::string, std::map<std::string, size_t>> env_uses;  // program -> environment -> recipes
    std::map<std::string, std::map<size_t, size_t>> state_uses;      // program -> state -> recipes
    std::map<std::string, size_t> state_of;                          // guest words -> state
    std::vector<size_t> state_recipe;                                // state -> a recipe that holds it
    std::set<std::vector<std::string>> drawn;
    std::map<uint32_t, size_t> banks, viewports, starts, types;
    for (const auto& id : envs.GetMemberNames()) {
        const auto& e = envs[id];
        banks[static_cast<uint32_t>(Num(e["texture_bound"]))]++;
        if (Num(e["stage"]) != static_cast<uint32_t>(Shader::Stage::Fragment) && Num(e["stage"]) != static_cast<uint32_t>(Shader::Stage::Compute))
            viewports[static_cast<uint32_t>(Num(e["viewport_transform_state"]))]++;
        if (Num(e["stage"]) != static_cast<uint32_t>(Shader::Stage::Compute)) starts[static_cast<uint32_t>(Num(e["guest_start_address"]) % 32)]++;
        for (const auto& t : e["texture_types"]) types[static_cast<uint32_t>(Num(t[1]))]++;
    }
    const auto& recipes = profile["recipes"];
    for (uint32_t i = 0; i < recipes.size(); ++i) {
        const auto& r = recipes[i];
        if (r["kind"].asString() != "graphics") continue;
        const auto words = ShaderProfile::Canonical(r["guest_words"]);
        const auto [found, added] = state_of.try_emplace(words, state_recipe.size());
        if (added) state_recipe.push_back(i);
        std::vector<std::string> keys;
        for (const auto& id : r["environments"]) {
            const auto key = envs[id.asString()]["shader"].asString();
            keys.push_back(key);
            ++env_uses[key][id.asString()];
            ++state_uses[key][found->second];
        }
        std::sort(keys.begin(), keys.end());
        drawn.insert(std::move(keys));
    }
    const uint32_t bank = Mode(banks, 2U), viewport = Mode(viewports, 1U), start32 = Mode(starts, 16U);
    const auto type = static_cast<Shader::TextureType>(Mode(types, static_cast<uint32_t>(Shader::TextureType::Color2D)));
    std::cout << "session: " << recipes.size() << " recipes, " << state_recipe.size() << " states, " << env_uses.size()
              << " programs; game facts: texture bank " << bank << ", viewport " << viewport << ", start mod 32 " << start32
              << ", texture type " << static_cast<uint32_t>(type) << '\n';
    std::cout << "harvest: " << harvest.programs.size() << " programs, " << harvest.groups.size() << " program sets\n";

    const Shader::HostTranslateInfo host = StaticProgram::Host();

    std::map<std::string, size_t> outcome;
    std::map<std::string, std::optional<std::string>> made;  // program -> environment id, or none
    std::map<std::string, std::string> codes;                // programs new to the profile, for Discover
    const auto environment = [&](const std::string& key, const ShaderProfile::HarvestedProgram& program) -> std::optional<std::string> {
        if (const auto found = env_uses.find(key); found != env_uses.end()) {
            std::string best;
            size_t most = 0;
            for (const auto& [id, count] : found->second)
                if (count > most) { best = id; most = count; }
            return best;
        }
        if (const auto found = made.find(key); found != made.end()) return found->second;
        auto& result = made[key];
        const auto stage = static_cast<Shader::Stage>(program.stage - 1);
        const uint32_t start = 0x100000 + start32;
        if (!StaticProgram::Relocatable(program.code, start)) {
            ++outcome["program not relocatable"];
            return result;
        }
        try {
            StaticProgram::Environment env(program.code, stage, start, program.constants, bank, viewport, type);
            Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_blocks;
            Shader::ObjectPool<Shader::IR::Inst> insts;
            Shader::ObjectPool<Shader::IR::Block> blocks;
            Shader::Maxwell::Flow::CFG cfg(env, flow_blocks, start + static_cast<uint32_t>(sizeof(Shader::ProgramHeader)));
            [[maybe_unused]] const auto translated = Shader::Maxwell::TranslateProgram(insts, blocks, env, cfg, host);
            auto model = env.Model(key);
            const auto id = "synthetic:" + key;
            profile["environments"][id] = std::move(model);
            profile["shaders"][key]["size"] = static_cast<uint32_t>(program.code.size());
            profile["shaders"][key]["references"] = JsonValue(JsonValueType::Array);
            if (const JsonValue& locator = program.locator; !locator.isNull()) profile["shaders"][key]["references"].Append(locator);
            codes.emplace(key, program.code);
            ++outcome["environment made from the files"];
            result = id;
        } catch (const std::exception& error) {
            ++outcome[std::string("translation stopped: ") + error.what()];
        }
        return result;
    };

    // Synthetic recipes, set by set, most used state first.
    JsonValue synthetic(JsonValueType::Array);
    size_t sets{};
    for (const auto& group : harvest.groups) {
        auto sorted = group;
        std::sort(sorted.begin(), sorted.end());
        if (drawn.contains(sorted)) { ++outcome["set drawn in the session"]; continue; }
        bool usable = true;
        std::map<size_t, size_t> score;
        for (const auto& key : group) {
            const auto& program = harvest.programs.at(key);
            // Vertex A pairs, geometry (its passthrough mask is draw state) and compute are left out.
            usable &= program.platform == ShaderProfile::Harvest::Switch1 && program.stage >= 1 && program.stage <= 5 && program.stage != 4;
            if (const auto found = state_uses.find(key); found != state_uses.end())
                for (const auto& [state, count] : found->second) score[state] += count;
        }
        if (!usable) { ++outcome["set with stages left out"]; continue; }
        if (score.empty()) { ++outcome["set with no program in the session"]; continue; }
        std::vector<std::string> ids;
        std::array<uint64_t, 6> hashes{};
        uint32_t previous_stage = 0;
        for (const auto& key : group) {
            const auto& program = harvest.programs.at(key);
            const auto id = environment(key, program);
            if (!id || program.stage <= previous_stage) { usable = false; break; }
            previous_stage = program.stage;
            ids.push_back(*id);
            hashes[program.stage] = ShaderProfile::ProgramKeyHash(key);
        }
        if (!usable) { ++outcome["set with a program left out"]; continue; }
        std::vector<std::pair<size_t, size_t>> ranked;
        for (const auto& [state, count] : score) ranked.emplace_back(count, state);
        std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
        // States in rank order: with model layouts, the most used ones with each layout the model
        // files give the set; otherwise the most used ones as they are.
        std::vector<std::pair<size_t, std::optional<BfresLayouts::Layout>>> picks;
        if (const auto known = layouts.find(sorted); known != layouts.end()) {
            ++outcome["set with model layouts"];
            for (size_t i = 0; i < ranked.size() && i < model_states; ++i)
                for (const auto& layout : known->second) picks.emplace_back(ranked[i].second, layout);
        } else {
            for (size_t i = 0; i < ranked.size() && i < per_set; ++i) picks.emplace_back(ranked[i].second, std::nullopt);
        }
        for (const auto& [state, layout] : picks) {
            JsonValue recipe = recipes[static_cast<uint32_t>(state_recipe[state])];
            if (layout) {
                std::vector<uint32_t> words;
                for (const auto& n : std::as_const(recipe)["guest_words"]) words.push_back(static_cast<uint32_t>(Num(n)));
                words = BfresLayouts::Apply(std::move(words), *layout);
                if (!Vulkan::GuestPipelineState::FromWords(words)) { ++outcome["model layout the guest state refuses"]; continue; }
                recipe["guest_words"] = JsonValue(JsonValueType::Array);
                for (const auto w : words) recipe["guest_words"].Append(JsonValue(w));
            }
            recipe["environments"] = JsonValue(JsonValueType::Array);
            for (const auto& id : ids) recipe["environments"].Append(JsonValue(id));
            recipe["shader_hashes"] = JsonValue(JsonValueType::Array);
            for (const auto h : hashes) recipe["shader_hashes"].Append(h ? JsonValue(std::to_string(h)) : JsonValue(0U));
            recipe["synthetic"] = true;
            recipe.removeMember("played");
            synthetic.Append(std::move(recipe));
        }
        ++sets;
    }
    for (uint32_t i = 0; i < synthetic.size(); ++i) profile["recipes"].Append(std::as_const(synthetic)[i]);
    std::cout << "synthetic: " << synthetic.size() << " recipes for " << sets << " program sets, " << codes.size()
              << " programs new to the profile\n";
    for (const auto& [what, count] : outcome) std::cout << "  " << count << "  " << what << '\n';

    // Where the new programs lie in the game files, then the file itself.
    ShaderProfile::ExportReport report;
    ShaderProfile::Discover(options, profile, codes, report);
    size_t unlocated{};
    for (const auto& [key, code] : codes) unlocated += profile["shaders"][key]["references"].empty();
    std::cout << "programs located: " << codes.size() - unlocated << " of " << codes.size() << '\n';
    ShaderProfile::CanonicalizeEnvironments(profile);
    const auto bytes = ShaderProfile::PackCompact(profile, 19);
    // Checked and never over an existing file: a failed write is an error, not a pack.
    ShaderProfile::Publish(fs::u8path(argv[7]), bytes);
    const auto written = ShaderProfile::InspectCompact(ShaderProfile::Unpack(bytes), options.title_id);
    std::cout << "written: " << written.graphics << " graphics recipes (" << written.synthetic << " synthetic), "
              << written.programs << " programs, " << written.environments << " environments, " << bytes.size() << " bytes\n";
    return 0;
}
