// SPDX-License-Identifier: GPL-2.0-or-later
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <random>
#include <set>
#include <stdexcept>
#include <unordered_set>
#include "module_common/log.h"
#include "yuzu_video_core/cbuf_size_dependencies.h"
#include "common/bit_cast.h"
#include "common/cityhash.h"
#include "video_settings.h"
#include "yuzu_video_core/guest_pipeline_registers.h"
#include "yuzu_video_core/renderer_vulkan/vertex_input_mapping.h"
#include "yuzu_video_core/shader_profile_guest_state.h"
#include "yuzu_video_core/texture_cache/format_lookup_table.h"

namespace Common::Log {
LogLevel g_classLevel[static_cast<uint8_t>(LogClass::Count)]{};
void FmtLogMessageImpl(LogClass, LogLevel, const char*, unsigned int, const char*,
                       const char*, const fmt::format_args&) {}
}
VideoSettings videoSettings{};
void assert_fail_impl(const char *, uint32_t, const char *, const char *) { throw std::runtime_error("renderer assertion"); }
[[noreturn]] void unreachable_impl(const char *, uint32_t, const char *, const char *) { throw std::runtime_error("renderer unreachable"); }

using namespace Vulkan;
using namespace VideoCommon;
using Maxwell = Tegra::Engines::Maxwell3D::Regs;
static constexpr size_t RECORDED_STATE_BYTES = 984;
static constexpr uint64_t RECORDED_FORMAT_HASH = 0xe67fb9bbcc6031baull;
using VideoCommon::FindUnreplacedPipelineAlias;
using VideoCommon::PublishNormalizedPipelineAlias;
#include "legacy_fixed_state.inc"
#include "legacy_guest_words.inc"
#include "draw_blocks_fixture.h"

static void Check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

static DynamicFeatures Features(unsigned bits) {
    return {bool(bits&1), bool(bits&2), bool(bits&4), bool(bits&8),
            bool(bits&16), bool(bits&32), bool(bits&64)};
}

static void Initialise(Maxwell& regs) {
    regs.gl_front_face = Maxwell::FrontFace::CounterClockWise;
    regs.gl_cull_face = Maxwell::CullFace::Back;
    regs.polygon_mode_front = Maxwell::PolygonMode::Fill;
    regs.patch_vertices = 3;
    regs.depth_test_func = Maxwell::ComparisonOp::Less_GL;
    regs.alpha_test_func = Maxwell::ComparisonOp::Always_GL;
    regs.stencil_front_op.func = Maxwell::ComparisonOp::Always_GL;
    regs.stencil_back_op.func = Maxwell::ComparisonOp::Always_GL;
    regs.logic_op.op = Maxwell::LogicOp::Op::Copy;
    regs.rasterize_enable = 1;
    regs.blend.color_op = Maxwell::Blend::Equation::Add_GL;
    regs.blend.alpha_op = Maxwell::Blend::Equation::Add_GL;
    regs.blend.color_source = Maxwell::Blend::Factor::One_GL;
    regs.blend.alpha_source = Maxwell::Blend::Factor::One_GL;
    regs.blend.color_dest = Maxwell::Blend::Factor::Zero_GL;
    regs.blend.alpha_dest = Maxwell::Blend::Factor::Zero_GL;
    for (auto& blend : regs.blend_per_target) {
        blend.color_op = regs.blend.color_op;
        blend.alpha_op = regs.blend.alpha_op;
        blend.color_source = regs.blend.color_source;
        blend.alpha_source = regs.blend.alpha_source;
        blend.color_dest = regs.blend.color_dest;
        blend.alpha_dest = regs.blend.alpha_dest;
    }
    for (size_t i=0; i<regs.vertex_attrib_format.size(); ++i) {
        auto& a=regs.vertex_attrib_format[i];
        a.constant.Assign(i >= 4 ? 1U : 0U);
        a.buffer.Assign(static_cast<uint32_t>(i%4));
        a.type.Assign(Maxwell::VertexAttribute::Type::Float);
        a.size.Assign(Maxwell::VertexAttribute::Size::Size_R32_G32_B32_A32);
    }
}

// Pipeline caches on disk, recordings and .nxshader files of released versions hold these bytes:
// if this fails, the files of players stop working.
static void TestRecordedFormat() {
    static_assert(sizeof(FixedPipelineState) == RECORDED_STATE_BYTES);
    static_assert(GuestPipelineState::WordCount == 278);
    const std::unique_ptr<Maxwell> maxwell = std::make_unique<Maxwell>();
    Maxwell& regs = *maxwell;
    uint64_t hash = 0;
    const auto add = [&hash](const void* data, size_t size) {
        hash = hash * 31 + Common::CityHash64(static_cast<const char*>(data), size);
    };
    uint32_t seed = 1;
    const auto next = [&seed](uint32_t limit) {
        seed = seed * 1664525 + 1013904223;
        return (seed >> 8) % limit;
    };
    for (uint32_t round = 0; round < 64; ++round) {
        Initialise(regs);
        regs.gl_cull_test_enabled = next(2);
        regs.depth_test_enable = next(2);
        regs.depth_write_enabled = next(2);
        regs.stencil_enable = next(2);
        regs.alpha_test_enabled = next(2);
        regs.alpha_test_ref = static_cast<float>(next(256)) / 255.0f;
        regs.alpha_test_func = static_cast<Maxwell::ComparisonOp>(1 + next(8));
        regs.depth_test_func = static_cast<Maxwell::ComparisonOp>(1 + next(8));
        regs.point_size = static_cast<float>(next(64));
        for (size_t i = 0; i < regs.rt.size(); ++i) {
            regs.rt[i].format = next(2) != 0 ? Tegra::RenderTargetFormat::A8B8G8R8_UNORM
                                             : Tegra::RenderTargetFormat::NONE;
            regs.blend.enable[i] = next(2);
            regs.color_mask[i].raw = next(2) * 0x1111;
        }
        for (size_t i = 0; i < regs.vertex_streams.size(); ++i) {
            regs.vertex_streams[i].enable.Assign(next(2));
            regs.vertex_streams[i].stride.Assign(next(4096));
            regs.vertex_streams[i].frequency = next(8);
            regs.vertex_stream_instances.is_instanced[i] = next(2);
            regs.vertex_attrib_format[i].offset.Assign(next(4096));
        }
        const GuestPipelineState guest = VideoCommon::CaptureRegisters(
            regs, static_cast<VideoCommon::IR::Topology>(next(10)), {});
        const std::vector<uint32_t> words = guest.Words();
        add(words.data(), words.size() * sizeof(uint32_t));
        for (unsigned bits = 0; bits < 128; ++bits) {
            const FixedPipelineState state = guest.Project(Features(bits));
            add(&state, state.Size());
        }
    }
    if (hash != RECORDED_FORMAT_HASH) {
        std::cerr << "recorded format: " << std::hex << hash << std::endl;
        throw std::runtime_error("the recorded pipeline state changed");
    }
}

int main() try {
    TestRecordedFormat();
    // First HLE translation narrows conservative CBUF sizes. Its normalized
    // alias must retain replacement-free eligibility for a later plain draw.
    {
        std::unordered_map<int, std::shared_ptr<int>> cache;
        std::unordered_set<int> unreplaced;
        const auto pipeline = std::make_shared<int>(1);
        cache.emplace(10, pipeline);
        unreplaced.insert(10);
        Check(PublishNormalizedPipelineAlias(10, 11, pipeline, cache, unreplaced),
              "normalized HLE pipeline alias missing");
        Check(cache.at(11) == pipeline && unreplaced.contains(11),
              "normalized alias lost replacement-free HLE eligibility");
        Check(FindUnreplacedPipelineAlias(11, cache, unreplaced) == pipeline,
              "plain draw would queue a new build instead of sharing HLE twin");
        Check(!PublishNormalizedPipelineAlias(10, 11, pipeline, cache, unreplaced),
              "existing alias republished");
        // Replacement-bearing shaders must keep their own native combinations.
        cache.emplace(20, pipeline);
        Check(PublishNormalizedPipelineAlias(20, 21, pipeline, cache, unreplaced) &&
                  !unreplaced.contains(21), "replacement-bearing alias became reusable");
        Check(!FindUnreplacedPipelineAlias(21, cache, unreplaced),
              "replacement-bearing twin reused before translation");
        const auto other = std::make_shared<int>(2);
        cache.emplace(31, other);
        Check(!PublishNormalizedPipelineAlias(10, 31, pipeline, cache, unreplaced) &&
                  cache.at(31) == other && !unreplaced.contains(31),
              "conflicting pipeline inherited unrelated HLE eligibility");
        Check(!PublishNormalizedPipelineAlias(10, 10, pipeline, cache, unreplaced),
              "identity alias published");
        cache.emplace(40, nullptr);unreplaced.insert(40);unreplaced.insert(41);
        Check(!FindUnreplacedPipelineAlias(40, cache, unreplaced) &&
                  !FindUnreplacedPipelineAlias(41, cache, unreplaced),
              "missing or failed HLE pipeline reused");
    }
    // A test which never compares alpha must not multiply shader recipes or
    // pipeline keys when the guest animates its unused alpha reference.
    {
        auto regs = std::make_unique<Maxwell>();
        Initialise(*regs);
        const auto capture = [&] {
            return VideoCommon::CaptureRegisters(*regs, VideoCommon::IR::Topology::Triangles,
                                               VideoCommon::IR::DrawParameterSource::Guest);
        };
        regs->alpha_test_enabled = 0;
        regs->alpha_test_ref = 0.25f;
        const auto disabled = capture();
        regs->alpha_test_ref = 0.75f;
        Check(disabled.Words() == capture().Words(), "disabled alpha reference split recipe");

        regs->alpha_test_enabled = 1;
        for (const auto op : {Maxwell::ComparisonOp::Always_GL,
                              Maxwell::ComparisonOp::Never_GL,
                              Maxwell::ComparisonOp::Always_D3D,
                              Maxwell::ComparisonOp::Never_D3D}) {
            regs->alpha_test_func = op;
            regs->alpha_test_ref = 0.75f;
            const auto first = capture();
            regs->alpha_test_ref = 0.125f;
            const auto second = capture();
            Check(first.Words() == second.Words(), "inactive alpha test split recipe");
            for (unsigned bits = 0; bits < 128; ++bits) {
                const auto a = first.Project(Features(bits)), b = second.Project(Features(bits));
                Check(a == b && a.Hash() == b.Hash(), "inactive alpha test split host key");
                FixedPipelineState live{};
                FixedPipelineState::RefreshFlags dirty{true, true, true, true};
                VideoCommon::RefreshFromRegisters(live, *regs, VideoCommon::IR::Topology::Triangles,
                    VideoCommon::IR::DrawParameterSource::Guest, Features(bits), dirty);
                Check(live == b, "live alpha key differs from recipe projection");
            }
        }
        for (const auto op : {Maxwell::ComparisonOp::Less_GL, Maxwell::ComparisonOp::Equal_GL,
                              Maxwell::ComparisonOp::LessEqual_GL, Maxwell::ComparisonOp::Greater_GL,
                              Maxwell::ComparisonOp::NotEqual_GL, Maxwell::ComparisonOp::GreaterEqual_GL,
                              Maxwell::ComparisonOp::Less_D3D, Maxwell::ComparisonOp::Equal_D3D,
                              Maxwell::ComparisonOp::LessEqual_D3D, Maxwell::ComparisonOp::Greater_D3D,
                              Maxwell::ComparisonOp::NotEqual_D3D, Maxwell::ComparisonOp::GreaterEqual_D3D}) {
            regs->alpha_test_func = op;
            regs->alpha_test_ref = 0.125f;
            const auto active = capture();
            regs->alpha_test_ref = 0.375f;
            Check(active.Words() != capture().Words(), "active alpha reference was discarded");
        }

        // Old serialized profiles remain readable; their inactive reference
        // is canonicalized only after the original word-field validation.
        auto old_words = disabled.Words();
        old_words[12] = 0x3f000000U;
        const auto imported = GuestPipelineState::FromWords(old_words);
        Check(imported.has_value() && imported->Words() == disabled.Words(),
              "old inactive-alpha recipe failed to normalize");
    }
    // The recorder follows the blocks of the draws, group by group. Whatever the registers do, it
    // must hold what a capture of all the registers gives.
    {
        std::unique_ptr<Maxwell> regs = std::make_unique<Maxwell>();
        Initialise(*regs);
        // Blocks leave out targets without a size and vertex streams without an address, like the
        // framebuffer and the live key. Registers keep them, so this test has neither.
        for (Maxwell::RenderTargetConfig& target : regs->rt) {
            target.width = target.height = 64;
            target.depth.Assign(1);
        }
        for (Maxwell::VertexStream& stream : regs->vertex_streams) {
            stream.address_low = 0x1000;
        }
        DrawBlocksFixture draws;
        GuestPipelineState followed{};
        std::mt19937 random{1224};
        const auto pick = [&](uint32_t count) { return static_cast<uint32_t>(random() % count); };
        size_t changed_draws{};
        for (unsigned step = 0; step < 20000; ++step) {
            for (uint32_t writes = pick(3); writes != 0; --writes) {
                const uint32_t slot = pick(4);
                switch (pick(26)) {
                case 0: regs->vertex_attrib_format[slot].offset.Assign(pick(8) * 4); break;
                case 1: regs->vertex_attrib_format[slot].constant.Assign(pick(2)); break;
                case 2: regs->vertex_stream_instances.is_instanced[slot] = pick(2); break;
                case 3: regs->vertex_streams[slot].frequency = pick(3); break;
                case 4: regs->vertex_streams[slot].stride.Assign(pick(4) * 16); break;
                case 5: regs->vertex_streams[slot].address_low = pick(3) * 0x1000 + 0x1000; break;
                case 6: regs->vertex_streams[slot].enable.Assign(pick(2)); break;
                case 7: regs->rt_control.count.Assign(pick(5)); break;
                case 8: regs->rt[slot].address_low = pick(3) * 0x10000; break;
                case 9:
                    regs->rt[slot].format = pick(2) != 0
                                                ? Tegra::RenderTargetFormat::A8B8G8R8_UNORM
                                                : Tegra::RenderTargetFormat::R16G16B16A16_FLOAT;
                    break;
                case 10: regs->zeta_enable = pick(2); break;
                case 11:
                    regs->zeta.format = pick(2) != 0 ? Tegra::DepthFormat::Z32_FLOAT
                                                     : Tegra::DepthFormat::Z24_UNORM_S8_UINT;
                    regs->zeta.address_low = 0x90000;
                    regs->zeta_size.width = regs->zeta_size.height = 64;
                    break;
                case 12: regs->blend.enable[slot] = pick(2); break;
                case 13:
                    regs->blend.color_source = pick(2) != 0 ? Maxwell::Blend::Factor::Source1Color_GL
                                                            : Maxwell::Blend::Factor::One_GL;
                    break;
                case 14: regs->color_mask[slot].R.Assign(pick(2)); break;
                case 15: regs->viewport_transform[slot].swizzle.raw = pick(8); break;
                case 16: regs->depth_test_func = static_cast<Maxwell::ComparisonOp>(0x200 + pick(8)); break;
                case 17: regs->depth_test_enable = pick(2); break;
                case 18: regs->gl_cull_test_enabled = pick(2); break;
                case 19: regs->point_size = static_cast<float>(pick(3)); break;
                case 20: regs->alpha_test_enabled = pick(2); break;
                case 21: regs->alpha_test_func = static_cast<Maxwell::ComparisonOp>(0x200 + pick(8)); break;
                case 22: regs->alpha_test_ref = static_cast<float>(pick(3)); break;
                case 23: regs->transform_feedback_enabled = pick(2); break;
                case 24: regs->transform_feedback.controls[slot].stride = pick(4) * 4; break;
                default: regs->stream_out_layout[slot][0].attribute0.Assign(pick(4)); break;
                }
            }
            const VideoCommon::IR::Topology topology =
                static_cast<VideoCommon::IR::Topology>(3 + pick(3));
            const VideoCommon::IR::DrawParameterSource hint =
                pick(4) == 0 ? VideoCommon::IR::DrawParameterSource::Host
                             : VideoCommon::IR::DrawParameterSource::Guest;
            const VideoCommon::IR::DrawBlocks& blocks = draws.Draw(*regs, topology, hint);
            // Changes add up over the draws that are not observed
            if (pick(3) == 0) {
                continue;
            }
            changed_draws += draws.changes != 0;
            followed.Refresh(blocks, draws.changes);
            draws.changes = 0;
            Check(followed.Words() == GuestPipelineState::Capture(blocks).Words(),
                  "a change of the blocks was missed");
            Check(followed.Words() ==
                      VideoCommon::CaptureRegisters(*regs, topology, hint).Words(),
                  "blocks and registers give different recipes");
        }
        Check(changed_draws > 5000, "the recipe walk changed too little");
    }
    // Disabled vertex metadata cannot affect guest recipes or projected keys.
    // Exercise all host classes, HLE/plain, and full-size transform-feedback keys.
    {
        auto regs=std::make_unique<Maxwell>();
        struct AllLoads { bool Generic(size_t) const { return true; } } loads;
        for(bool hle:{false,true})for(bool xfb:{false,true}) {
            Initialise(*regs);regs->transform_feedback_enabled=xfb;
            const VideoCommon::IR::DrawParameterSource hint=hle?VideoCommon::IR::DrawParameterSource::Host:VideoCommon::IR::DrawParameterSource::Guest;
            const auto capture=[&]{return VideoCommon::CaptureRegisters(*regs,VideoCommon::IR::Topology::Triangles,hint);};
            const auto base=capture();
            for(size_t i=4;i<Maxwell::NumVertexAttributes;++i) {
                auto& attr=regs->vertex_attrib_format[i];
                attr.buffer.Assign(static_cast<uint32_t>((i*17)%32));attr.offset.Assign(static_cast<uint32_t>(i*37));
                attr.type.Assign(Maxwell::VertexAttribute::Type::UInt);
                attr.size.Assign(Maxwell::VertexAttribute::Size::Size_R32);
            }
            // A disabled-only stream must not introduce an instancing divisor.
            regs->vertex_stream_instances.is_instanced[31]=1;regs->vertex_streams[31].frequency=31;
            const auto disabled=capture();
            Check(base.Words()==disabled.Words(),"disabled vertex metadata leaked into guest words");
            const auto decoded=GuestPipelineState::FromWords(disabled.Words());
            Check(decoded.has_value(),"new canonical vertex recipe rejected");
            for(unsigned bits=0;bits<128;++bits) {
                const auto a=base.Project(Features(bits)),b=disabled.Project(Features(bits));
                Check(a==b && a.Hash()==b.Hash() && a.Size()==b.Size() &&
                      std::memcmp(&a,&b,a.Size())==0,"disabled vertex metadata split a host key");
                Check(decoded->Project(Features(bits))==a,"canonical vertex recipe round-trip split key");
                Check(a.enabled_divisors==b.enabled_divisors && a.binding_divisors==b.binding_divisors,
                      "disabled vertex metadata affected instancing");
                if(!(bits&32)) {
                    const auto ma=MakeVertexInputMapping(a,loads),mb=MakeVertexInputMapping(b,loads);
                    Check(ma.locations==mb.locations && ma.bindings==mb.bindings &&
                          ma.num_attributes==mb.num_attributes && ma.num_bindings==mb.num_bindings,
                          "disabled vertex metadata changed compact input mapping");
                }
            }
            const auto original=regs->vertex_attrib_format[0];
            for(int field=0;field<4;++field) {
                auto& attr=regs->vertex_attrib_format[0];attr=original;
                if(field==0)attr.buffer.Assign(2);
                if(field==1)attr.offset.Assign(100);
                if(field==2)attr.type.Assign(Maxwell::VertexAttribute::Type::UInt);
                if(field==3)attr.size.Assign(Maxwell::VertexAttribute::Size::Size_R32);
                const auto enabled=capture();
                Check(enabled.Words()!=disabled.Words(),"active vertex metadata merged in guest words");
                for(unsigned bits=0;bits<128;++bits) {
                    const auto a=disabled.Project(Features(bits)),b=enabled.Project(Features(bits));
                    if(!(bits&32) || field==2)Check(a!=b,"active vertex layout/type merged in host key");
                }
            }
            regs->vertex_attrib_format[0]=original;
            regs->vertex_attrib_format[4].constant.Assign(0);
            const auto enabled=capture();
            for(unsigned bits=0;bits<128;++bits)
                Check(enabled.Project(Features(bits))!=disabled.Project(Features(bits)),"enabled and disabled attribute merged");
        }
    }
    {
        auto regs=std::make_unique<Maxwell>();Initialise(*regs);
        std::set<std::string> previous,current;
        for(unsigned i=0;i<256;++i) {
            regs->vertex_attrib_format[4].offset.Assign(i*4);
            regs->vertex_attrib_format[5].buffer.Assign(i%32);
            FixedPipelineState state{};LegacyState legacy{};
            FixedPipelineState::RefreshFlags a{true,true,true,true},b=a;
            VideoCommon::RefreshFromRegisters(state, *regs,VideoCommon::IR::Topology::Triangles,
                VideoCommon::IR::DrawParameterSource::Guest,Features(67),a);
            legacy.RefreshReference(*regs,VideoCommon::IR::Topology::Triangles,
                VideoCommon::IR::DrawParameterSource::Guest,Features(67),b);
            previous.emplace(reinterpret_cast<const char*>(&legacy),state.Size());
            current.emplace(reinterpret_cast<const char*>(&state),state.Size());
        }
        Check(previous.size()==256 && current.size()==1,"disabled vertex layout corpus did not deduplicate");
    }
    size_t checks{};
    for (unsigned bits=0; bits<128; ++bits) {
        auto regs=std::make_unique<Maxwell>();
        Initialise(*regs);
        const auto features=Features(bits);
        FixedPipelineState local{};
        LegacyState reference{};
        for (unsigned step=0; step<64; ++step) {
            // Transition history exercises stale fields and dirty-bit side effects.
            const bool dirty_input=step%3==0 || step==0;
            const bool dirty_blend=step%4==0 || step==0;
            const bool dirty_viewport=step%5==0 || step==0;
            if (dirty_input) {
                regs->vertex_attrib_format[0].offset.Assign(step*4);
                regs->vertex_attrib_format[1].type.Assign(
                    static_cast<Maxwell::VertexAttribute::Type>(1+step%7));
                regs->vertex_stream_instances.is_instanced[0]=step%2;
                regs->vertex_streams[0].frequency=step%3;
            }
            if (dirty_blend) {
                regs->blend.enable[0]=1;
                regs->blend.color_source = step%8==0 ? Maxwell::Blend::Factor::Source1Color_GL
                                                     : Maxwell::Blend::Factor::One_GL;
                regs->color_mask[0].R.Assign(step%2);
                regs->blend.color_op=static_cast<Maxwell::Blend::Equation>(1+step%5);
            }
            if (dirty_viewport) regs->viewport_transform[0].swizzle.raw=step;
            regs->vertex_streams[0].enable.Assign(step%2);
            regs->rt_control.count.Assign(1);
            regs->rt[0].address_low = 0x10000;
            regs->rt[0].format = step%6==0 ? Tegra::RenderTargetFormat::NONE
                                          : Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
            regs->vertex_streams[0].stride.Assign(step*4);
            regs->window_origin.flip_y.Assign(step%2);
            regs->depth_write_enabled=step%2;
            regs->zeta_enable=step%3==0;
            regs->zeta.format=static_cast<Tegra::DepthFormat>(20+step%2);
            regs->gl_cull_test_enabled=step%2;
            regs->logic_op.enable=step%2;
            regs->logic_op.op=static_cast<Maxwell::LogicOp::Op>(0x1500+step%16);
            regs->transform_feedback_enabled=step%7==0;
            regs->transform_feedback.controls[0].stride=step*4;
            regs->stream_out_layout[0][0].attribute0.Assign(step);
            const VideoCommon::IR::Topology topology=static_cast<VideoCommon::IR::Topology>(step%15);
            const VideoCommon::IR::DrawParameterSource hint=step%2 ? VideoCommon::IR::DrawParameterSource::Host : VideoCommon::IR::DrawParameterSource::Guest;
            FixedPipelineState::RefreshFlags a{dirty_input, dirty_viewport, dirty_blend, dirty_blend};
            auto b=a;
            VideoCommon::RefreshFromRegisters(local, *regs, topology, hint, features, a);
            reference.RefreshReference(*regs, topology, hint, features, b);
            // Deliberate change from the frozen implementation: inactive depth
            // formats do not affect the native render pass or translated shaders.
            if (reference.depth_enabled == 0) reference.depth_format.Assign(0);
            // Deliberate canonicalization: disabled input metadata has no consumer.
            for(auto& attr:reference.attributes)if(!attr.enabled)attr.raw=0;
            Check(std::memcmp(&local, &reference, sizeof(local))==0, "refactor differs from frozen legacy state");
            Check(a.vertex_input==b.vertex_input && a.viewport_swizzles==b.viewport_swizzles &&
                  a.blending==b.blending && a.blend_enable==b.blend_enable, "dirty-bit transitions differ");
            const VideoCommon::GuestPipelineState guest=VideoCommon::CaptureRegisters(*regs, topology, hint);
            const auto projected=guest.Project(features);
            const auto decoded=GuestPipelineState::FromWords(guest.Words());
            Check(decoded.has_value() && decoded->Words()==guest.Words() &&
                  decoded->Project(features)==projected, "recipe round-trip changed state");
            std::array<uint32_t, GuestPipelineState::WordCount+2> guarded{};
            guarded.front() = 0x12345678; guarded.back() = 0x87654321;
            guest.WriteWords(std::span<uint32_t,GuestPipelineState::WordCount>(guarded.data()+1,GuestPipelineState::WordCount));
            const auto legacy_words=LegacyWords(guest);
            Check(guarded.front()==0x12345678 && guarded.back()==0x87654321 &&
                  std::equal(legacy_words.begin(),legacy_words.end(),guarded.begin()+1),
                  "allocation-free writer changed legacy words or bounds");
            if (!(local==projected)) {
                std::cerr << "projection mismatch features=" << bits << " step=" << step << '\n';
                const auto* x=reinterpret_cast<const unsigned char*>(&local);
                const auto* y=reinterpret_cast<const unsigned char*>(&projected);
                for (size_t i=0;i<local.Size();++i) if(x[i]!=y[i]) { std::cerr << "byte " << i << " legacy=" << unsigned(x[i]) << " projected=" << unsigned(y[i]) << '\n'; break; }
                throw std::runtime_error("guest projection differs from legacy effective key");
            }
            Check((guest.complete.raw1&63)==0 && guest.complete.vertex_stride_workaround==0,
                  "guest state contains host options");
            ++checks;
        }
    }
    auto regs=std::make_unique<Maxwell>(); Initialise(*regs);
    for (unsigned bits=0; bits<128; ++bits) {
        regs->zeta_enable=0;
        regs->zeta.format=static_cast<Tegra::DepthFormat>(20);
        VideoCommon::GuestPipelineState disabled=VideoCommon::CaptureRegisters(*regs, VideoCommon::IR::Topology::Triangles,
            VideoCommon::IR::DrawParameterSource::Guest);
        auto old_words=disabled.Words();
        old_words[2] |= 20U << 6; // Existing v2 profiles retain this inactive field.
        const auto legacy=GuestPipelineState::FromWords(old_words);
        Check(legacy.has_value(), "existing recipe with inactive depth format rejected");
        Check(legacy->Project(Features(bits))==disabled.Project(Features(bits)),
              "existing recipe retained irrelevant depth format");
        FixedPipelineState old_cache=legacy->complete;
        old_cache.NormalizeInactiveFields();
        Check(old_cache.depth_format==0, "legacy local cache format was not normalized");
        regs->zeta_enable=1;
        VideoCommon::GuestPipelineState enabled=VideoCommon::CaptureRegisters(*regs, VideoCommon::IR::Topology::Triangles,
            VideoCommon::IR::DrawParameterSource::Guest);
        regs->zeta.format=static_cast<Tegra::DepthFormat>(21);
        VideoCommon::GuestPipelineState different=VideoCommon::CaptureRegisters(*regs, VideoCommon::IR::Topology::Triangles,
            VideoCommon::IR::DrawParameterSource::Guest);
        Check(enabled.Project(Features(bits))!=different.Project(Features(bits)),
              "active depth format variants were merged");
    }
    regs->zeta_enable=0;
    regs->blend.enable[0]=1;
    VideoCommon::GuestPipelineState first=VideoCommon::CaptureRegisters(*regs, VideoCommon::IR::Topology::Triangles, VideoCommon::IR::DrawParameterSource::Guest);
    regs->vertex_attrib_format[0].offset.Assign(64);
    VideoCommon::GuestPipelineState layout=VideoCommon::CaptureRegisters(*regs, VideoCommon::IR::Topology::Triangles, VideoCommon::IR::DrawParameterSource::Guest);
    Check(first.Words()!=layout.Words(), "vertex layout combinations merged");
    Check(first.Project(Features(63))==layout.Project(Features(63)), "test requires same dynamic host key");
    Check(first.Project(Features(0))!=layout.Project(Features(0)), "static target lost vertex layout combination");
    regs->color_mask[0].R.Assign(1);
    VideoCommon::GuestPipelineState blend=VideoCommon::CaptureRegisters(*regs, VideoCommon::IR::Topology::Triangles, VideoCommon::IR::DrawParameterSource::Guest);
    Check(blend.Words()!=layout.Words(), "blend combinations merged");
    Check(blend.Project(Features(63))==layout.Project(Features(63)), "dynamic blend should share local key");
    Check(blend.Project(Features(0))!=layout.Project(Features(0)), "static target lost blend combination");
    auto invalid=blend.Words(); invalid[0]=999;
    Check(!GuestPipelineState::FromWords(invalid), "unknown recipe schema accepted");
    invalid=blend.Words(); invalid[1]|=1;
    Check(!GuestPipelineState::FromWords(invalid), "host-dependent recipe accepted");
    invalid=blend.Words(); invalid.pop_back();
    Check(!GuestPipelineState::FromWords(invalid), "truncated recipe accepted");
    invalid=blend.Words(); invalid[4]=256;
    Check(!GuestPipelineState::FromWords(invalid), "out-of-range narrow field accepted");
    // What earlier draws left behind stays out of a static key, and comes back when a draw needs it.
    {
        const VideoCommon::IR::DrawParameterSource hint = VideoCommon::IR::DrawParameterSource::Guest;
        const VideoCommon::IR::Topology topology = VideoCommon::IR::Topology::Triangles;
        const auto features = Features(1 | 2 | 64);
        const uint64_t first_two = 0xF;
        auto leftovers = std::make_unique<Maxwell>();
        Initialise(*leftovers);
        for (size_t i = 0; i < 4; ++i) {
            leftovers->vertex_streams[i].enable.Assign(1);
            leftovers->vertex_streams[i].stride.Assign(16 + static_cast<uint32_t>(i) * 8);
        }
        leftovers->vertex_stream_instances.is_instanced[3] = 1;
        leftovers->vertex_streams[3].frequency = 7;
        leftovers->rt_control.count.Assign(1);
        leftovers->rt[0].address_low = 0x10000;
        leftovers->rt[0].format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
        leftovers->color_mask[0].R.Assign(1);
        leftovers->color_mask[1].G.Assign(1);
        leftovers->blend.enable[1] = 1;
        const auto key_of = [&](uint64_t declared) {
            VideoCommon::FixedPipelineState state = VideoCommon::CaptureRegisters(*leftovers, topology, hint).Project(features);
            state.MaskUnusedState(declared);
            return state;
        };
        const auto base = key_of(first_two);
        Check(base.attachments[0].raw != 0, "bound target lost its write mask");
        Check(base.attachments[1].raw == 0, "target without a format stayed in the key");
        Check(base.attributes[1].enabled != 0, "declared attribute was cleared");
        Check(base.attributes[2].raw == 0 && base.attributes[3].raw == 0, "undeclared attributes stayed in the key");
        Check(base.vertex_strides[1] != 0, "stride of a read stream was cleared");
        Check(base.vertex_strides[2] == 0 && base.vertex_strides[3] == 0, "stride of an unread stream stayed in the key");
        Check(base.binding_divisors[3] == 0 && (base.enabled_divisors >> 3) == 0, "divisor of an unread stream stayed in the key");

        leftovers->color_mask[1].B.Assign(1);
        leftovers->vertex_attrib_format[2].offset.Assign(32);
        leftovers->vertex_streams[3].stride.Assign(64);
        leftovers->vertex_streams[3].frequency = 9;
        Check(key_of(first_two) == base, "leftovers split a key");

        leftovers->color_mask[0].G.Assign(1);
        Check(key_of(first_two) != base, "write mask of a bound target was ignored");
        leftovers->color_mask[0].G.Assign(0);
        leftovers->vertex_attrib_format[0].offset.Assign(16);
        Check(key_of(first_two) != base, "layout of a declared attribute was ignored");
        leftovers->vertex_attrib_format[0].offset.Assign(0);
        leftovers->vertex_streams[1].stride.Assign(80);
        Check(key_of(first_two) != base, "stride of a read stream was ignored");
        leftovers->vertex_streams[1].stride.Assign(24);
        Check(key_of(first_two) == base, "test did not restore its state");

        // A stream stays in the key while any declared attribute reads it.
        leftovers->vertex_attrib_format[0].buffer.Assign(3);
        Check(key_of(first_two).vertex_strides[3] != 0, "stride of a stream read by another attribute was cleared");
        Check(key_of(first_two).binding_divisors[3] != 0, "divisor of a stream read by another attribute was cleared");
        leftovers->vertex_attrib_format[0].buffer.Assign(0);

        // Draws only refresh what changed: the next shader's inputs and the next pass's targets
        // must find what this draw's mask cleared.
        FixedPipelineState::MaskedFields saved{};
        FixedPipelineState state{};
        const auto draw = [&](uint64_t declared, bool dirty) {
            FixedPipelineState::RefreshFlags flags{dirty, dirty, dirty, dirty};
            state.RestoreMaskedFields(saved);
            VideoCommon::RefreshFromRegisters(state, *leftovers, topology, hint, features, flags);
            state.SaveMaskedFields(saved);
            state.MaskUnusedState(declared);
        };
        draw(first_two, true);
        Check(state == key_of(first_two), "draw key differs from the projected key");
        draw(0xFF, false);
        Check(state == key_of(0xFF), "a cleared attribute did not come back for the next shader");
        Check(state.attributes[2].enabled != 0 && state.attributes[3].enabled != 0, "attributes were lost across draws");
        Check(state.binding_divisors[3] != 0, "divisor was lost across draws");
        draw(first_two, false);
        Check(state == key_of(first_two), "the narrower shader's key changed after a wider one");
        const FixedPipelineState single = key_of(first_two);
        leftovers->rt[1].format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
        leftovers->rt[1].address_low = 0x20000;
        Check(key_of(first_two) == single, "stale format past the count enabled MRT");
        leftovers->rt_control.count.Assign(2);
        leftovers->rt[1].address_low = 0;
        Check(key_of(first_two) == single, "unbound second target enabled MRT");
        leftovers->rt[1].address_low = 0x20000;
        draw(first_two, false);
        Check(state == key_of(first_two), "draw key differs from the projected key after a target was bound");
        Check(state.attachments[1].raw != 0, "the write mask of a newly bound target was lost");
        leftovers->rt[1].format = Tegra::RenderTargetFormat::NONE;

        // Dynamic features keep their own rules.
        VideoCommon::FixedPipelineState dynamic = VideoCommon::CaptureRegisters(*leftovers, topology, hint).Project(Features(63));
        dynamic.MaskUnusedState(first_two);
        Check(dynamic.DynamicAttributeType(0) != 0 && dynamic.DynamicAttributeType(2) == 0, "dynamic attribute types were not masked");
    }
    // Profiles store the registers of a recipe. One with an addressed color target must survive
    // export, and a profile saved before the capture checked the count and the address keeps
    // its formats.
    {
        namespace GuestState = VideoCommon::ShaderProfile::GuestState;
        using Target = Maxwell::RenderTargetConfig;
        auto targets = std::make_unique<Maxwell>();
        Initialise(*targets);
        targets->rt_control.count.Assign(3);
        targets->rt[0].address_low = 0x10000;
        targets->rt[0].format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
        targets->rt[2].address_low = 0x30000;
        targets->rt[2].format = Tegra::RenderTargetFormat::R16G16B16A16_FLOAT;
        const std::vector<uint32_t> words = VideoCommon::CaptureRegisters(
            *targets, VideoCommon::IR::Topology::Triangles,
            VideoCommon::IR::DrawParameterSource::Guest).Words();
        const auto registers = GuestState::FromWords(words);
        Check(registers.has_value(), "recipe with an addressed color target dropped on export");
        Check(GuestState::ToWords(*registers) == words, "exported color targets decode differently");
        const auto is_target_register = [](uint32_t key) {
            if (key == offsetof(Maxwell, rt_control) / 4) return true;
            for (size_t i = 0; i < Maxwell::NumRenderTargets; ++i) {
                const size_t base = offsetof(Maxwell, rt) + i * sizeof(Target);
                if (key == (base + offsetof(Target, address_low)) / 4 ||
                    key == (base + offsetof(Target, address_high)) / 4) return true;
            }
            return false;
        };
        GuestState::Registers legacy;
        for (const auto& entry : *registers) {
            if (!is_target_register(entry.first)) legacy.push_back(entry);
        }
        Check(legacy.size() < registers->size(), "export wrote no target count or address");
        Check(GuestState::ToWords(legacy) == words, "older profile lost its color formats");
    }
    {
        using VideoCommon::FindPixelFormat;
        using VideoCore::Surface::PixelFormat;
        using enum Tegra::Texture::ComponentType;
        using Tegra::Texture::TextureFormat;
        Check(FindPixelFormat(TextureFormat::R32G32, UINT, UINT, UINT, SINT, false) == PixelFormat::R32G32_UINT,
              "a type in a component that the format does not have lost the format");
        Check(FindPixelFormat(TextureFormat::R8, UNORM, FLOAT, SINT, UINT, false) == PixelFormat::R8_UNORM,
              "unused types of a one component format lost the format");
        Check(!FindPixelFormat(TextureFormat::R32G32, UINT, FLOAT, UINT, UINT, false),
              "two used components of different types found a format");
        Check(!FindPixelFormat(TextureFormat::R32G32B32A32, UINT, UINT, UINT, SINT, false),
              "a used alpha type was ignored");
    }
    std::cout << "PASS: " << checks << " projections, full legacy-state equality, dirty-bit equality, hidden vertex/blend combinations preserved\n";
    return 0;
} catch(const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << '\n'; return 1;
}
