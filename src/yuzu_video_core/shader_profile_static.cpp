// SPDX-License-Identifier: GPL-2.0-or-later
#include "yuzu_video_core/shader_profile_static.h"
#include "yuzu_video_core/shader_profile_pairs.h"
#include "yuzu_video_core/shader_profile_parallel.h"
#include "yuzu_shader_recompiler/frontend/maxwell/control_flow.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate_program.h"
#include "yuzu_shader_recompiler/object_pool.h"
#include "yuzu_video_core/guest_pipeline_state.h"
#include "yuzu_video_core/shader_profile_compact.h"
#include "yuzu_video_core/shader_profile_harvest.h"
#include "yuzu_video_core/shader_profile_program.h"
#include "yuzu_video_core/shader_profile_validation.h"
#include <algorithm>
#include <atomic>
#include <stdexcept>
#include <utility>

namespace VideoCommon::ShaderProfile
{
namespace
{
using Maxwell = Tegra::Engines::Maxwell3D::Regs;
// Facts of every NVN game: where texture handles are bound, and the default viewport transform.
constexpr uint32_t TextureBank = 2, ViewportTransform = 1, Start = 0x100010;
// Compute programs have no header and start on 0x100 bytes.
constexpr uint32_t ComputeStart = 0x100000, ComputeStage = 6;
// The NVN control section of a fragment program: early depth and stencil tests are asked for.
constexpr size_t EarlyTestsOffset = 0x718;

// What the pipeline of a set needs to know of one of its programs.
struct Facts {
    JsonValue environment;
    std::string error;
    std::array<StaticProgram::InputType, 32> inputs{};
    uint32_t read_inputs{}, colors{};
    bool early_tests{};
    StaticProgram::Dispatch dispatch{};
};

Facts Study(const std::string& key, const HarvestedProgram& program, const Shader::HostTranslateInfo& host) {
    Facts facts;
    const Shader::Stage stage = static_cast<Shader::Stage>(program.stage - 1);
    const bool compute = stage == Shader::Stage::Compute;
    if (compute) {
        const std::optional<StaticProgram::Dispatch> dispatch = StaticProgram::Dispatch::Read(program.control);
        if (!dispatch) {
            facts.error = "compute program without its dispatch";
            return facts;
        }
        facts.dispatch = *dispatch;
    }
    const uint32_t start = compute ? ComputeStart : Start;
    if (!StaticProgram::Relocatable(program.code, start, compute)) {
        facts.error = "program not relocatable";
        return facts;
    }
    try {
        StaticProgram::Environment env(program.code, stage, start, program.constants, TextureBank, ViewportTransform, Shader::TextureType::Color2D, facts.dispatch);
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_blocks;
        Shader::ObjectPool<Shader::IR::Inst> insts;
        Shader::ObjectPool<Shader::IR::Block> blocks;
        const auto translate = [&] {
            Shader::Maxwell::Flow::CFG cfg(env, flow_blocks, start + (compute ? 0U : static_cast<uint32_t>(sizeof(Shader::ProgramHeader))));
            return Shader::Maxwell::TranslateProgram(insts, blocks, env, cfg, host);
        };
        Shader::IR::Program translated = translate();
        if (env.TakeFetchesAsBuffers(translated)) translated = translate();
        facts.environment = env.Model(key);
        if (stage == Shader::Stage::VertexB) {
            facts.inputs = StaticProgram::InputTypes(translated);
            for (uint32_t i = 0; i < 32; ++i) facts.read_inputs |= translated.info.loads.Generic(i) ? 1U << i : 0;
        }
        for (uint32_t i = 0; i < translated.info.stores_frag_color.size(); ++i) facts.colors |= translated.info.stores_frag_color[i] ? 1U << i : 0;
        facts.early_tests = stage == Shader::Stage::Fragment && program.control.size() > EarlyTestsOffset && (program.control[EarlyTestsOffset] & 1) != 0;
    } catch (const std::exception& error) {
        facts.error = std::string("translation stopped: ") + error.what();
    }
    return facts;
}

// The made-up state of a set.
std::vector<uint32_t> GuestWords(const Facts& vertex, const Facts* fragment) {
    VideoCommon::GuestPipelineState guest;
    VideoCommon::FixedPipelineState& state = guest.complete;
    state.topology.Assign(Maxwell::PrimitiveTopology::Triangles);
    state.ndc_minus_one_to_one.Assign(1);
    state.polygon_mode.Assign(VideoCommon::FixedPipelineState::PackPolygonMode(Maxwell::PolygonMode::Fill));
    state.alpha_test_func.Assign(VideoCommon::FixedPipelineState::PackComparisonOp(Maxwell::ComparisonOp::Always_GL));
    state.depth_enabled.Assign(1);
    state.depth_format.Assign(static_cast<uint32_t>(Tegra::DepthFormat::Z32_FLOAT));
    state.provoking_vertex_last.Assign(1);
    state.point_size = Common::BitCast<uint32_t>(1.0f);
    state.viewport_swizzles.fill(0x6420); // x, y, z, w
    state.dynamic_state.rasterize_enable.Assign(1);
    if (fragment) {
        state.early_z.Assign(fragment->early_tests ? 1 : 0);
        for (size_t i = 0; i < state.color_formats.size(); ++i) {
            if (((fragment->colors >> i) & 1) == 0) continue;
            // Not an 8-bit format: hosts that round those their own way (Apple's) get another shader
            // for them, and most draws of the games measured have wider targets.
            state.color_formats[i] = static_cast<uint8_t>(Tegra::RenderTargetFormat::R16G16B16A16_FLOAT);
            state.attachments[i].mask_r.Assign(1);
            state.attachments[i].mask_g.Assign(1);
            state.attachments[i].mask_b.Assign(1);
            state.attachments[i].mask_a.Assign(1);
        }
    }
    using Attribute = Maxwell::VertexAttribute;
    uint32_t offset = 0;
    for (uint32_t i = 0; i < 32; ++i) {
        if (((vertex.read_inputs >> i) & 1) == 0) continue;
        VideoCommon::FixedPipelineState::VertexAttribute& attribute = state.attributes[i];
        attribute.enabled.Assign(1);
        attribute.buffer.Assign(0);
        attribute.offset.Assign(offset);
        attribute.type.Assign(static_cast<uint32_t>(vertex.inputs[i] == StaticProgram::InputType::Signed     ? Attribute::Type::SInt
                                               : vertex.inputs[i] == StaticProgram::InputType::Unsigned ? Attribute::Type::UInt
                                                                                                        : Attribute::Type::Float));
        attribute.size.Assign(static_cast<uint32_t>(Attribute::Size::Size_R32_G32_B32_A32));
        offset += 16;
    }
    guest.enabled_vertex_streams = 1;
    state.vertex_strides[0] = static_cast<uint16_t>(offset);
    return guest.Words();
}
} // namespace

StaticPipelines MakeStaticPipelines(const HarvestReport & harvest, const ResourceProgress & progress)
{
    const auto show = [&](size_t done, size_t all) {
        if (progress && !progress(done, all)) throw std::runtime_error("Shader profile operation cancelled");
    };
    StaticPipelines result;
    std::map<std::string, Facts> facts;
    std::vector<std::pair<MatchedSet, bool>> sets;
    for (const std::vector<std::string> & group : harvest.groups)
    {
        uint32_t stages = 0;
        bool usable = true;
        for (const std::string & key : group)
        {
            const HarvestedProgram & program = harvest.programs.at(key);
            // Geometry and tessellation depend on more of the draw; a program is there once.
            usable &= program.platform == Harvest::Switch1 && (program.stage == 1 || program.stage == 5) && ((stages >> program.stage) & 1) == 0;
            stages |= 1U << program.stage;
        }
        if (usable && group.size() == 1 && stages == 1U << Harvest::Fragment) continue; // MatchedSets
        if (!usable || ((stages >> 1) & 1) == 0)
        {
            ++result.left_out["set with other stages, left out"];
            continue;
        }
        sets.push_back({{group}, false});
        std::ranges::sort(sets.back().first.programs, {}, [&](const std::string & key) { return harvest.programs.at(key).stage; });
        for (const std::string & key : group) facts.try_emplace(key);
    }
    for (MatchedSet & set : MatchedSets(harvest, [&] { show(0, 0); }))
    {
        for (const std::string & key : set.programs) facts.try_emplace(key);
        sets.push_back({std::move(set), true});
        ++result.matched;
    }
    std::vector<std::string> dispatches;
    for (const auto & [key, program] : harvest.programs)
        if (program.stage == ComputeStage && program.platform == Harvest::Switch1)
        {
            dispatches.push_back(key);
            facts.try_emplace(key);
        }
    // Each program once.
    const Shader::HostTranslateInfo host = StaticProgram::Host();
    std::vector<std::pair<const std::string, Facts> *> work;
    for (std::pair<const std::string, Facts> & entry : facts) work.push_back(&entry);
    std::atomic<size_t> done{};
    Parallel(work.size(), [&](size_t i) {
        work[i]->second = Study(work[i]->first, harvest.programs.at(work[i]->first), host);
        show(++done, work.size());
    });
    for (auto & [key, fact] : facts)
    {
        if (!fact.error.empty())
            ++result.left_out[fact.error];
        else
            result.shaders[key] = {std::make_shared<const std::string>(harvest.programs.at(key).code), std::move(fact.environment)};
    }
    for (auto & [entry, matched] : sets)
    {
        auto & [set, unlikely] = entry;
        const Facts * by_stage[6]{};
        StaticPipeline pipeline;
        bool usable = true;
        for (const std::string & key : set)
        {
            const uint8_t stage = harvest.programs.at(key).stage;
            by_stage[stage] = &facts.at(key);
            usable &= by_stage[stage]->error.empty();
            pipeline.shader_hashes[stage] = ProgramKeyHash(key);
        }
        if (!usable)
        {
            ++result.left_out["set with a program left out"];
            continue;
        }
        pipeline.programs = std::move(set);
        pipeline.matched = matched;
        pipeline.unlikely = unlikely;
        pipeline.guest_words = GuestWords(*by_stage[1], by_stage[5]);
        result.pipelines.push_back(std::move(pipeline));
    }
    for (std::string & key : dispatches)
    {
        const Facts & fact = facts.at(key);
        if (!fact.error.empty()) continue;
        StaticPipeline pipeline;
        pipeline.compute = true;
        pipeline.shader_hashes[0] = ProgramKeyHash(key);
        pipeline.workgroup_size = fact.dispatch.workgroup;
        pipeline.shared_memory_size = fact.dispatch.shared_memory;
        pipeline.programs.push_back(std::move(key));
        result.pipelines.push_back(std::move(pipeline));
    }
    return result;
}

uint64_t RecipeWork(const Recipe & recipe)
{
    uint64_t bytes{};
    for (const SharedShaderBytes & environment : recipe.environments) bytes += environment.size();
    return bytes;
}

std::vector<FoundRecipe> StaticRecipes(const StaticPipelines & found)
{
    struct Ready
    {
        SharedShaderBytes environment;
        uint64_t hash{};
    };
    std::map<std::string, Ready> ready;
    for (const auto & [key, shader] : found.shaders)
        ready[key] = {EnvironmentBytes(shader.environment, shader.code), ProgramHash(*shader.code)};
    std::vector<FoundRecipe> recipes;
    recipes.reserve(found.pipelines.size());
    for (const StaticPipeline & pipeline : found.pipelines)
    {
        Recipe recipe;
        recipe.compute = pipeline.compute;
        recipe.synthetic = true;
        recipe.guest_words = pipeline.guest_words;
        recipe.workgroup_size = pipeline.workgroup_size;
        recipe.shared_memory_size = pipeline.shared_memory_size;
        for (const std::string & key : pipeline.programs)
        {
            const Ready & program = ready.at(key);
            recipe.environments.push_back(program.environment);
            const size_t slot = static_cast<size_t>(std::ranges::find(pipeline.shader_hashes, ProgramKeyHash(key)) - pipeline.shader_hashes.begin());
            recipe.shader_hashes[slot] = program.hash;
        }
        recipes.push_back({std::move(recipe), pipeline.unlikely ? Likelihood::Unlikely : pipeline.matched ? Likelihood::Matched : Likelihood::Stored});
    }
    return recipes;
}

std::vector<Recipe> OrderRecipes(std::vector<FoundRecipe> found, const StaticOrderOptions & options, size_t * foreground_count)
{
    constexpr uint8_t FirstUnlikely = 3;
    struct Ranked
    {
        uint8_t tier{}; // the order in shader_profile_static.h
        bool non_compute{};
        uint64_t work{};
        Recipe recipe;
    };
    std::vector<Ranked> ranked;
    ranked.reserve(found.size());
    for (auto & [recipe, likelihood] : found)
    {
        if (std::ranges::any_of(recipe.environments, [](const SharedShaderBytes & program) { return program.size() > MaxPreparedProgram; })) continue;
        const bool preferred = std::ranges::any_of(recipe.shader_hashes, [&](uint64_t hash) { return hash && options.preferred_shaders.contains(hash); });
        if (recipe.compute && options.skip_compute.contains(recipe.shader_hashes[0])) continue;
        if (!recipe.compute && options.skip_graphics.contains(recipe.shader_hashes)) continue;
        // An unlikely set stays one with a shader seen in play: that shader has likelier sets.
        const uint8_t tier = likelihood == Likelihood::Unlikely ? (preferred ? FirstUnlikely : FirstUnlikely + 1) : preferred ? 0 : likelihood == Likelihood::Matched ? 2 : 1;
        const uint64_t work = RecipeWork(recipe);
        ranked.push_back({tier, !recipe.compute, work, std::move(recipe)});
    }
    // Within each tier: compute first, then smallest work first (in MK8D 70 % of drawn sets are
    // among the smallest, in 30 % of the work).
    std::ranges::stable_sort(ranked, [](const Ranked & a, const Ranked & b) {
        return std::tie(a.tier, a.non_compute, a.work) < std::tie(b.tier, b.non_compute, b.work);
    });
    std::vector<Recipe> recipes;
    recipes.reserve(ranked.size());
    size_t fg = 0;
    for (Ranked & item : ranked)
    {
        if (item.tier < FirstUnlikely) ++fg;
        recipes.push_back(std::move(item.recipe));
    }
    if (foreground_count) *foreground_count = fg;
    return recipes;
}
} // namespace VideoCommon::ShaderProfile
