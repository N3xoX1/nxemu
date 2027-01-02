#include "common/div_ceil.h"
#include "common/scope_exit.h"
#include "video_settings.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/buffer_cache/uniform_stream_reuse.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/dma_pusher.h"
#include "common/alignment.h"
#include "yuzu_video_core/engines/engine_upload.h"
#include "yuzu_video_core/engines/fermi_2d.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/engines/maxwell_dma.h"
#include "yuzu_video_core/engines/puller.h"
#include "yuzu_video_core/engines/register_changes.h"
#include "yuzu_video_core/gpu_write_history.h"
#include "yuzu_video_core/ir/control_command.h"
#include "yuzu_video_core/ir/maxwell_frontend.h"
#include "yuzu_video_core/macro/macro.h"
#include <algorithm>
#include <array>
#include <bitset>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
VideoSettings videoSettings{};
using Maxwell3D = Tegra::Engines::Maxwell3D;
namespace Engines = Tegra::Engines;
constexpr uint32_t MacroRegistersStart = 0xe00, non_puller_methods = 0x40;
void Check(bool v, const char *s) {
  if (!v)
    throw std::runtime_error(s);
}
using Regs = Maxwell3D::Regs;
using Tegra::CachedMacro;
struct Memory {
  std::map<GPUVAddr, Regs::ReportSemaphore::Compare> values;
  unsigned reads{};
  void ReadBlock(GPUVAddr a, void *p, size_t n) {
    ++reads;
    Check(n == sizeof(values[a]), "read size");
    std::memcpy(p, &values[a], n);
  }
};
/// What the engine tells the GPU thread, see ir/graphics_state.h
struct IrState {
  VideoCommon::Bindings::Signal undeclared_effects;
  VideoCommon::Bindings::UniformSignals uniform_signals;
  VideoCommon::IR::FeedbackState feedback{};
  std::vector<VideoCommon::IR::DrawArgs> draws;
  std::vector<uint8_t> indices;
  void Apply(const uint32_t *, size_t) {}
  void Update() {}
  void OnDraw(const VideoCommon::IR::DrawArgs &args, std::span<const uint8_t> inline_indices) {
    draws.push_back(args);
    indices.assign(inline_indices.begin(), inline_indices.end());
  }
  void OnDrawEnd() {}
};
struct Draw {
  std::function<void()> on_flush = [] {};
  void DrawDeferred() { on_flush(); }
  std::function<void(uint32_t, uint32_t)> on_method = [](uint32_t, uint32_t) {};
  void ProcessMethodCall(uint32_t m, uint32_t a) { on_method(m, a); }
};
struct Raster {
  std::vector<VideoCommon::IR::SyncCommand> syncs;
  std::vector<VideoCommon::IR::ClearCommand> clears;
  std::vector<VideoCommon::QueryType> resets;
  unsigned texture_draws{}, lock_releases{};
  void Synchronize(VideoCommon::IR::SyncCommand command) { syncs.push_back(command); }
  void Draw(bool, uint32_t) {}
  void Clear(const VideoCommon::IR::ClearCommand &command) { clears.push_back(command); }
  void DrawTexture(const VideoCommon::IR::DrawTextureCommand &) { ++texture_draws; }
  void ResetCounter(VideoCommon::QueryType type) { resets.push_back(type); }
  void ApplyUniformPrefetch(size_t, uint32_t, const VideoCommon::UniformPrefetch &) {}
  void ResetUniformPrefetch(uint64_t) {}
  void ReleaseDrawLocks() { ++lock_releases; }
};
struct Macro {
  void ClearCode(uint32_t) {}
  void AddCode(uint32_t, uint32_t) {}
};
struct UploadState {
  unsigned execs{};
  std::vector<uint32_t> words;
  void ProcessExec(bool) { ++execs; }
  void ProcessData(const uint32_t *data, size_t count) { words.insert(words.end(), data, data + count); }
};
namespace Upload = Engines::Upload;
using Engines::ReadCommand;
constexpr uint32_t InstanceMaskRegister = 0xD1B;
#include "stream.inc"
struct Fixture : Engines::EngineInterface {
  std::vector<std::array<uint32_t, 4>> effects;
  std::vector<std::array<uint32_t, Regs::NUM_REGS>> observed;
  using Regs = Maxwell3D::Regs;
  Regs regs{}, shadow_state{};
  Memory memory_manager;
  Draw draw;
  Draw *draw_manager = &draw;
  Raster raster;
  Raster *rasterizer = &raster;
  struct DecodeSyncpoints {
    std::vector<uint32_t> increments;
    void IncrementHostAtDecode(uint32_t id) { increments.push_back(id); }
  } *decode_syncpoints{};
  IrState graphics;
  Macro macro;
  Macro *macro_engine = &macro;
  Upload::Registers upload_regs{};
  UploadState upload_state;
  std::array<uint32_t, 0x80> macro_positions{};
  bool execute_on = true;
  uint32_t executing_macro{};
  // Decode side state; without a decode thread the stream runs on DrainStream
  using HLECall = Maxwell3D::HLECall;
  static constexpr size_t PublishWords = 4096;
  static constexpr size_t EarlyPublishWords = 256;
  Regs front_regs{};
  Engines::WordStream stream;
  static constexpr size_t NoCBData = ~size_t{};
  size_t cb_data_header{};
  size_t cb_data_end{NoCBData};
  GPUVAddr cb_data_next{};
  // The tests compare the registers of both sides
  bool verify_registers{true};
  bool stream_writes_memory{};
  std::vector<std::pair<GPUVAddr, GPUVAddr>> stream_write_ranges;
  bool stream_writes_anywhere{};
  struct LongQueryReport {
    uint64_t value, timestamp;
  };
  void FrontMemoryWrite(GPUVAddr address, uint64_t size) {
    stream_write_ranges.emplace_back(address, address + size);
  }
  std::vector<HLECall> hle_calls;
  HLECall *back_hle{};
  size_t hle_count{};
  std::vector<std::pair<GPUVAddr, size_t>> macro_segments;
  std::vector<GPUVAddr> macro_addresses;
  bool current_macro_dirty{}, current_macro_payload{};
  bool AreFrontParametersFinal() const { return !current_macro_dirty && !current_macro_payload; }
  unsigned refreshes{}, unflushed_refreshes{};
  struct Back {
    template <typename F> void RunExclusive(F&& f) { f(); }
    bool IsRunningOut() const { return false; }
  } back;
  Back* back_queue = &back;
  void PublishRegularly();
  void FrontHLEMacro(CachedMacro*, const std::vector<uint32_t>&, uint32_t);
  void FrontConstBufferData(std::span<const uint32_t>);
  void FrontInlineUpload(GPUVAddr, uint32_t, const uint32_t*);
  std::vector<uint32_t> zero_words;
  // The parameters as the GPU left them
  std::vector<uint32_t> macro_params, gpu_params;
  void FrontRefreshParameters() {
    if (current_macro_payload) {
      ++refreshes;
      macro_params = gpu_params;
    }
  }
  // Which registers the IR blocks use. None unless a test sets them.
  std::array<uint8_t, Regs::NUM_REGS> ir_use_indices{};
  std::array<VideoCommon::IR::RegisterUse, 4> ir_use_values{};
  VideoCommon::IR::RegisterUseTable ir_uses{ir_use_indices.data(), ir_use_values.data()};
  VideoCommon::IR::RegisterUse ir_dirty{};
  VideoCommon::IR::FeedbackState front_feedback{};
  std::vector<VideoCommon::IR::QueryCommand> queries;
  std::vector<VideoCommon::IR::Predicate> conditions;
  struct Bind {
    size_t stage;
    uint32_t slot;
    bool enabled;
    GPUVAddr address;
    uint32_t size;
    bool operator==(const Bind &) const = default;
  };
  std::vector<Bind> binds;
  struct ConstWrite {
    GPUVAddr address;
    std::vector<uint32_t> words;
    bool operator==(const ConstWrite &) const = default;
  };
  std::vector<ConstWrite> const_writes;
  // Stream position of each emission
  std::vector<size_t> ir_emits;
  void EmitIrBlocks() {
    ir_emits.push_back(stream.Size());
    ir_dirty = 0;
  }

  Fixture() {
    draw.on_method = [this](uint32_t m, uint32_t a) {
      effects.push_back(
          {m, a, front_regs.reg_array[0x700], uint32_t(current_dma_segment)});
      observed.push_back(front_regs.reg_array);
    };
    method_sink.reserve(256);
    for (uint32_t i = 0; i < execution_mask.size(); ++i)
      execution_mask[i] = IsMethodExecutable(i);
  }
  bool IsMethodExecutable(uint32_t);
  uint32_t ProcessShadowRam(uint32_t, uint32_t);
  void ProcessRenderCondition(const VideoCommon::IR::Predicate &next) {
    conditions.push_back(next);
  }
  void ProcessQuery(const VideoCommon::IR::QueryCommand &query) { queries.push_back(query); }
  void ProcessCBBind(size_t stage, uint32_t slot, bool enabled, GPUVAddr address, uint32_t size) {
    binds.push_back({stage, slot, enabled, address, size});
  }
  void BackConstBufferData(GPUVAddr address, std::span<const uint32_t> words) {
    const_writes.push_back({address, {words.begin(), words.end()}});
  }
  bool ShouldExecuteClear() { return execute_on; }
  void FrontDraw(const VideoCommon::IR::DrawArgs &, std::span<const uint32_t> = {});
  void FrontClear(uint32_t);
  void FrontDrawTexture();
  void FrontFeedback();
  void FrontQuery();
  void FrontRenderCondition();
  void FrontUpload();
  void FrontSync(VideoCommon::IR::SyncOperation, uint32_t = 0);
  void FrontState();
  void ClearStream();
  void CallMethod(uint32_t, uint32_t, bool);
  void PushMethod(uint32_t, uint32_t) override;
  void PushMethodRun(uint32_t, std::span<const Tegra::CommandHeader>) override;
  void ConsumeSinkImpl() override;
  void CallMultiMethod(uint32_t m, const uint32_t *a, uint32_t n, uint32_t pending) override {
    for (uint32_t i = 0; i < n; ++i)
      CallMethod(m, a[i], pending - i <= 1);
  }
  void ProcessMacro(uint32_t m, const uint32_t *a, uint32_t n, bool last) {
    effects.push_back({m, *a, n, uint32_t(last)});
  }
  struct FrontUniform {
    GPUVAddr address;
    uint32_t size;
  };
  std::array<std::array<FrontUniform, Regs::MaxConstBuffers>, Regs::MaxShaderStage>
      front_uniforms{};
  void FrontPrefetchUniform(size_t, uint32_t) {}
  void FrontBindUniform(size_t);
  bool AnySegmentDirty(const std::vector<std::pair<GPUVAddr, size_t>> &) const {
    return false;
  }
  void RefreshParametersImpl(const std::vector<std::pair<GPUVAddr, size_t>> &,
                             std::vector<uint32_t> &, bool flush = true) {
    ++(flush ? refreshes : unflushed_refreshes);
  }
  void FrontWrite(uint32_t, uint32_t);
  template <typename Values>
  void FrontWriteRun(uint32_t, size_t, Values &&);
  void StreamHeader(StreamKind, uint32_t);
  void FrontCallMethod(uint32_t, uint32_t, uint32_t);
  static bool IsConditionReplaced(std::span<const uint32_t>);
  void RunWords(const uint32_t *, size_t, std::vector<HLECall> &);
  // Threaded: the stream runs at Publish, RunExclusive runs at once
  bool threaded{};
  bool IsThreaded() const { return threaded; }
  void DrainStream() {
    RunWords(stream.Data(), stream.Size(), hle_calls);
    ClearStream();
    stream_write_ranges.clear();
    stream_writes_anywhere = false;
  }
  void Publish() { DrainStream(); }
  void SyncBack() { DrainStream(); }
};

using Tegra::BufferMethods;
using Tegra::CommandHeader;
using Tegra::SubmissionMode;
namespace Settings {
bool strict_compute_ordering{};
bool IsStrictComputeOrderingEnabled() { return strict_compute_ordering; }
} // namespace Settings

struct Dma {
  struct State {
    uint32_t method{}, subchannel{}, method_count{};
    GPUVAddr dma_get = 0x1000;
    uint64_t dma_word_offset{};
    bool non_incrementing{}, is_last_call = true;
  } dma_state;
  bool dma_increment_once{};
  std::array<Engines::EngineInterface *, 8> subchannels{};
  std::array<Engines::EngineTypes, 8> subchannel_type;
  Dma() { subchannel_type.fill(Engines::EngineTypes::Maxwell3D); }
  struct Puller {
    void CallPullerMethod(Engines::Puller::MethodCall) const {}
    void CallMultiMethod(uint32_t, uint32_t, const uint32_t *, uint32_t, uint32_t) const {}
  } puller;
  mutable std::array<std::vector<std::pair<uint32_t, uint32_t>>, 8> front_sinks;
  mutable std::vector<Engines::Puller::MethodCall> pending_puller;
  static constexpr uint32_t ComputeInline = 0x6D;
  bool compute_payload_entry{};
  mutable Common::ScratchBuffer<uint32_t> reread_payload;
  struct MemoryManager {
    std::map<GPUVAddr, std::vector<uint32_t>> words;
    bool dirty{};
    mutable unsigned rereads{};
    bool IsMemoryDirty(GPUVAddr, std::size_t) const { return dirty; }
    void ReadBlockUnsafe(GPUVAddr address, void *dst, std::size_t size) const {
      ++rereads;
      const auto it = words.find(address);
      if (it != words.end()) {
        Check(size == it->second.size() * sizeof(uint32_t), "reread size");
        std::memcpy(dst, it->second.data(), size);
      }
    }
  } memory_manager;
  mutable std::array<uint32_t, non_puller_methods> front_puller_regs{};
  mutable std::vector<std::string> *events{};
  mutable std::vector<std::pair<uint32_t, uint32_t>> acquire_checks;
  bool acquires_met{};
  bool IsAcquireMet(uint32_t m, uint32_t a) const {
    acquire_checks.push_back({m, a});
    return acquires_met;
  }
  mutable bool unmet_acquire_seen{};
  mutable bool queued_dispatch{};
  mutable std::atomic<bool> strict_dispatch_wait{};
  mutable uint64_t launched_dispatches{};
  mutable uint64_t posted_dispatch{};
  mutable std::vector<uint64_t> ran_dispatches;
  void DispatchRan(uint64_t id) const { ran_dispatches.push_back(id); }
  Engines::EngineInterface *maxwell3d_engine{};
  struct Gpu {
    struct Queue {
      std::vector<std::string> **events;
      bool idle = true;
      void WaitIdle() { (*events)->push_back("wait"); }
      bool IsIdle() const { return idle; }
    } queue;
    Queue &BackQueue() { return queue; }
  };
  mutable Gpu gpu{{&events}};
  void UpdateUniformPrefetchAtAcquire(uint32_t, uint32_t) const;
  void FrontSyncpointIncrement(uint32_t, uint32_t) const {}
  void ResumeUniformPrefetch() const;
  bool threaded{};
  bool IsThreaded() const { return threaded; }
  void DrainMaxwell3D() const {}
  struct BackWrites {
    enum class Kind { Anywhere, Range, Nothing };
    Kind kind{Kind::Anywhere};
    GPUVAddr address{};
    uint64_t size{};
    GPUVAddr extra_address{};
    uint64_t extra_size{};
  };
  mutable std::vector<BackWrites> posted;
  /// Keeps the work queued, as the GPU thread would, until the test runs it
  bool defer{};
  mutable std::vector<std::function<void()>> queued;
  void PostBack(std::function<void()> &&work) const { PostBack(std::move(work), BackWrites{}); }
  void PostBack(std::function<void()> &&work, BackWrites writes) const {
    posted.push_back(writes);
    if (defer) {
      queued.push_back(std::move(work));
      return;
    }
    work();
  }
  void RunQueued() {
    for (auto &work : queued)
      work();
    queued.clear();
  }
  BackWrites PullerWrites(uint32_t, std::span<const uint32_t>) const;
  BackWrites EngineWrites(uint32_t, uint32_t) const;
  BackWrites UploadWrites(uint32_t) const;
  BackWrites CopyWrites() const;
  BackWrites BlitWrites() const;
  static uint64_t BlockLinearSize(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t);
  void TrackFrontRegister(uint32_t, uint32_t, uint32_t) const;
  void ApplyFrontSink(uint32_t) const;
  mutable std::array<std::array<uint32_t, 13>, 2> front_upload{};
  mutable std::array<uint32_t, 0x800> front_copy{};
  mutable std::array<uint32_t, 0x258> front_blit{};
  std::vector<std::pair<uint32_t, uint32_t>> &SinkFor(uint32_t) const;
  void ProcessCommands(std::span<const CommandHeader>);
  void SetState(const CommandHeader &);
  void CallMethod(uint32_t) const;
  void CallMultiMethod(const uint32_t *, uint32_t) const;
};
struct QueuedFixture : Fixture {
  void PushMethod(uint32_t m, uint32_t a) override { EngineInterface::PushMethod(m, a); }
  void PushMethodRun(uint32_t m, std::span<const CommandHeader> a) override {
    EngineInterface::PushMethodRun(m, a);
  }
};
struct BaselineDma : Dma {
  void ProcessCommands(std::span<const CommandHeader>);
  void SetState(const CommandHeader &);
  void CallMethod(uint32_t) const;
  void CallMultiMethod(const uint32_t *, uint32_t) const;
};
#include "baseline.inc"
#include "dma.inc"
#include "engine.inc"

CommandHeader Header(uint32_t m, uint32_t n, SubmissionMode mode, uint32_t channel = 0) {
  CommandHeader h{};
  h.method.Assign(m);
  h.arg_count.Assign(n);
  h.mode.Assign(mode);
  h.subchannel.Assign(channel);
  return h;
}
void Append(std::vector<CommandHeader> &c, uint32_t m, std::initializer_list<uint32_t> a,
            SubmissionMode mode = SubmissionMode::Increasing) {
  c.push_back(Header(m, uint32_t(a.size()), mode));
  for (uint32_t v : a)
    c.push_back(CommandHeader{v});
}
void Compare(Fixture &a, Fixture &b) {
  a.ConsumeSink();
  b.ConsumeSink();
  a.DrainStream();
  b.DrainStream();
  Check(a.regs.reg_array == b.regs.reg_array, "register mismatch");
  Check(a.regs.reg_array == a.front_regs.reg_array, "a register was not sent to verify");
  Check(a.shadow_state.reg_array == b.shadow_state.reg_array,
        "shadow mismatch");
  Check(a.observed == b.observed, "register state at executable mismatch");
  Check(a.effects == b.effects, "executable effects/order/address mismatch");
}
void MacroStreamTests() {
  // A macro that draws, and what it leaves in the registers
  struct Effects : CachedMacro {
    Fixture& f;
    std::vector<uint32_t> executed;
    explicit Effects(Fixture& f_) : f(f_) {}
    void Execute(const std::vector<uint32_t>& parameters, uint32_t) override {
      executed.push_back(parameters[0]);
    }
    void FrontEffects(const std::vector<uint32_t>& parameters) override {
      f.front_regs.reg_array[0x700] = parameters[0];
    }
  };
  Fixture f;
  {
    Fixture run;
    run.verify_registers = false;
    run.ir_use_values = {0, 1};
    run.ir_use_indices[0x701] = 1;
    run.FrontWrite(0x700, 1);
    Check(run.ir_dirty == 0, "a register no block reads marked one");
    run.FrontWriteRun(0x700, 3, [](size_t i) { return static_cast<uint32_t>(4 + i); });
    Check(run.front_regs.reg_array[0x702] == 6 && run.ir_dirty == 1 && run.stream.Empty(),
          "registers went to the GPU thread");
  }
  Effects effects(f);
  f.FrontWrite(MAXWELL3D_REG_INDEX(index_buffer.limit_addr_low), 0x123);
  f.FrontWrite(InstanceMaskRegister, 0xFF);
  f.FrontWrite(MAXWELL3D_REG_INDEX(const_buffer.address_low), 0x4000);
  f.FrontHLEMacro(&effects, {42}, 0);
  f.FrontWrite(InstanceMaskRegister, 0);
  const Maxwell3D::MacroRegisters& snapshot = f.hle_calls[0].registers;
  Check(snapshot.index_buffer.limit_addr_low == 0x123 && snapshot.instance_mask == 0xFF &&
            snapshot.const_buffer == 0x4000 && !snapshot.topology,
        "the macro lost the registers of its call");
  f.DrainStream();
  Check(effects.executed == std::vector<uint32_t>{42} && f.front_regs.reg_array[0x700] == 42,
        "the macro did not run, or left other registers");
  f.FrontWrite(MAXWELL3D_REG_INDEX(topology_override),
               static_cast<uint32_t>(Regs::PrimitiveTopologyOverride::Lines));
  f.FrontHLEMacro(&effects, {42}, 0);
  Check(f.hle_calls[0].registers.topology == Regs::PrimitiveTopology::Lines ||
            f.front_regs.primitive_topology_control !=
                Regs::PrimitiveTopologyControl::UseSeparateState,
        "the macro lost the topology override");
  f.DrainStream();

  // Dirty indirect arguments stay on the GPU unless Execute needs a fallback, the guest copy is
  // read again without a flush
  f.hle_calls.resize(1);
  auto& call = f.hle_calls[0];
  call.program = &effects;
  call.recheck = true;
  call.dirty = true;
  const std::array<uint32_t, 1> words{StreamHLE};
  f.RunWords(words.data(), words.size(), f.hle_calls);
  Check(f.refreshes == 0, "indirect execution forced a GPU argument readback");
  Check(f.unflushed_refreshes == 1, "GPU-written parameters kept the decode thread copy");
  call.dirty = false;
  f.RunWords(words.data(), words.size(), f.hle_calls);
  Check(f.refreshes == 1, "CPU-written parameters were not refreshed");

  // A uniform prefetch rebinds its slot, a prefetch reset rebinds everything
  {
    const uint32_t stage = 2, index = 5;
    const std::array<uint32_t, 8> prefetch{StreamPrefetch | ((stage | (index << 3)) << 8), 0x1000, 0, 0x100,
                                      0, StreamPrefetchReset, 0, 0};
    const VideoCommon::Bindings::UniformSignals::Versions before = f.graphics.uniform_signals.Binding();
    f.RunWords(prefetch.data(), 5, f.hle_calls);
    const VideoCommon::Bindings::UniformSignals::Versions& after = f.graphics.uniform_signals.Binding();
    Check(after[stage][index] == before[stage][index] + 1 && after[0][0] == before[0][0],
          "a uniform prefetch kept the published binding of its slot");
    f.RunWords(prefetch.data() + 5, 3, f.hle_calls);
    Check(after[0][0] == before[0][0] + 1 && after[4][17] == before[4][17] + 1,
          "a prefetch reset kept the published uniform bindings");
  }

  // Macros that only write run on the decode side, with the parameters the GPU wrote
  struct Lowered : CachedMacro {
    Fixture& f;
    explicit Lowered(Fixture& f_) : f(f_) {}
    bool OnlyWrites() const override { return true; }
    void Execute(const std::vector<uint32_t>& p, uint32_t) override { f.FrontWrite(0x701, p[0]); }
  };
  Fixture g;
  Lowered lowered(g);
  g.macro_params = {5};
  g.FrontHLEMacro(&lowered, g.macro_params, 0);
  Check(g.hle_count == 0 && g.refreshes == 0, "clean parameters did not lower to register writes");
  g.DrainStream();
  Check(g.regs.reg_array[0x701] == 5, "lowered register write was lost");
  g.current_macro_payload = true;
  g.gpu_params = {6};
  g.FrontHLEMacro(&lowered, g.macro_params, 0);
  Check(g.hle_count == 0 && g.refreshes == 1, "payload parameters were not read again");
  g.DrainStream();
  Check(g.regs.reg_array[0x701] == 6, "the macro ran before the GPU wrote its parameters");

  // Uploads of zeros are queued without their data
  {
    Fixture z;
    z.verify_registers = false;
    z.FrontInlineUpload(0x100001000, 0x1002, nullptr);
    Check(z.stream.Size() < 16 && z.stream_write_ranges.size() == 1 &&
              z.stream_write_ranges[0] ==
                  std::pair<GPUVAddr, GPUVAddr>{0x100001000, 0x100002002} &&
              !z.stream_writes_anywhere,
          "an upload of zeros queued its data, or did not tell its range");
    z.DrainStream();
    Check(z.upload_regs.line_length_in == 0x1002 && z.upload_regs.line_count == 1 &&
              z.upload_regs.dest.Address() == 0x100001000 && z.upload_state.execs == 1 &&
              z.upload_state.words == std::vector<uint32_t>(0x401),
          "an upload of zeros did not run");
    const uint32_t value = 7;
    z.upload_state.words.clear();
    z.FrontInlineUpload(0x2000, sizeof(value), &value);
    z.DrainStream();
    Check(z.upload_state.words == std::vector<uint32_t>{7}, "an upload of a macro lost its data");
  }

  {
    // Only parameters the GPU may have written make decode wait for the register effects
    Fixture t;
    t.threaded = true;
    Effects macro(t);
    t.FrontHLEMacro(&macro, {7}, 0);
    Check(t.hle_count == 1 && t.refreshes == 0 && t.front_regs.reg_array[0x700] == 7,
          "decode waited for a macro with known parameters");
    t.current_macro_payload = true;
    t.FrontHLEMacro(&macro, {8}, 0);
    // Once before Execute, once for decode
    Check(t.hle_count == 0 && t.refreshes == 2 && t.front_regs.reg_array[0x700] == 8,
          "decode did not refresh the parameters of the register effects");
  }
}

// The IR blocks go in the stream before the draw that uses them, and only after a change
void IrBlockTests() {
  constexpr uint32_t state = 0x700;
  Fixture f;
  f.threaded = true;
  f.verify_registers = false;
  f.ir_use_values = {0, 1};
  f.ir_use_indices[state] = 1;
  const std::array<CommandHeader, 2> values{CommandHeader{5}, CommandHeader{6}};
  f.PushMethodRun(state, values);
  Check(f.ir_dirty == 1 && f.ir_emits.empty(), "a register run did not mark its IR block");
  VideoCommon::IR::DrawArgs args{};
  args.count = 3;
  f.FrontDraw(args);
  Check(f.ir_emits == std::vector<size_t>{0} && !f.stream.Empty(),
        "the IR blocks were not queued before the draw");
  f.PushMethodRun(state, values);
  f.FrontDraw(args);
  Check(f.ir_emits.size() == 1, "unchanged registers queued the IR blocks again");
  f.PushMethod(state, 9);
  const std::array<uint32_t, 3> indices{7, 8, 9};
  args.indexed = 1;
  f.FrontDraw(args, indices);
  Check(f.ir_emits.size() == 2, "a changed register kept the old IR block");
  f.DrainStream();
  Check(f.graphics.draws.size() == 3 && f.graphics.draws[0].count == 3 && f.graphics.draws[0].indexed == 0 &&
            f.graphics.draws[2].indexed == 1 && f.graphics.indices.size() == sizeof(indices) &&
            std::memcmp(f.graphics.indices.data(), indices.data(), sizeof(indices)) == 0,
        "a draw lost its arguments or its indices");
  Check(f.raster.lock_releases == 0, "a draw gave back the locks draws keep");
  f.execute_on = false;
  f.FrontDraw(args);
  f.FrontClear(1);
  f.DrainStream();
  Check(f.graphics.draws.size() == 3 && f.raster.clears.empty(), "a skipped draw or clear ran");
}

// What the methods with effects queue
void CommandTests() {
  using VideoCommon::IR::SyncOperation;
  using Report = Regs::ReportSemaphore;
  Fixture f;
  f.verify_registers = false;
  const auto write = [&f](uint32_t method, uint32_t value) { f.CallMethod(method, value, true); };

  // Data that follows the last one goes in the same entry, and only then
  write(MAXWELL3D_REG_INDEX(const_buffer.size), 0x1000);
  write(MAXWELL3D_REG_INDEX(const_buffer.address_low), 0x8000);
  write(MAXWELL3D_REG_INDEX(const_buffer.offset), 0x10);
  write(MAXWELL3D_REG_INDEX(const_buffer.buffer), 1);
  write(MAXWELL3D_REG_INDEX(const_buffer.buffer) + 1, 2);
  write(MAXWELL3D_REG_INDEX(const_buffer.offset), 0x40);
  write(MAXWELL3D_REG_INDEX(const_buffer.buffer), 3);
  write(MAXWELL3D_REG_INDEX(wait_for_idle), 0);
  write(MAXWELL3D_REG_INDEX(const_buffer.buffer), 4);
  Check(f.front_regs.const_buffer.offset == 0x48, "constant data left another offset");
  f.DrainStream();
  write(MAXWELL3D_REG_INDEX(const_buffer.buffer), 5);
  f.DrainStream();
  const std::vector<Fixture::ConstWrite> expected{
      {0x8010, {1, 2}}, {0x8040, {3}}, {0x8044, {4}}, {0x8048, {5}}};
  Check(f.const_writes == expected, "constant data went elsewhere");
  Check(f.raster.syncs.size() == 1 && f.raster.syncs[0].operation == SyncOperation::WaitForIdle,
        "a barrier was lost");

  // A bind keeps the buffer the registers selected then
  const auto bind = [&](uint32_t slot, bool valid) {
    Regs::BindGroup group{};
    group.shader_slot.Assign(slot);
    group.valid.Assign(valid ? 1 : 0);
    write(MAXWELL3D_REG_INDEX(bind_groups[1].raw_config), group.raw_config);
  };
  bind(3, true);
  write(MAXWELL3D_REG_INDEX(const_buffer.address_low), 0x9000);
  bind(17, false);
  bind(31, true); // there is no such slot
  f.DrainStream();
  Check(f.binds == std::vector<Fixture::Bind>{{1, 3, true, 0x8000, 0x1000},
                                              {1, 17, false, 0x9000, 0x1000}},
        "constant buffer binds");

  // Queries
  write(MAXWELL3D_REG_INDEX(report_semaphore.address_low), 0x500);
  write(MAXWELL3D_REG_INDEX(report_semaphore.payload), 77);
  const auto query = [&](Report::Operation operation, bool is_short) {
    decltype(Report::query) value{};
    value.operation.Assign(operation);
    value.short_query.Assign(is_short ? 1 : 0);
    write(MAXWELL3D_REG_INDEX(report_semaphore.query), value.raw);
  };
  query(Report::Operation::Release, true);
  query(Report::Operation::ReportOnly, false);
  f.DrainStream();
  using Flags = VideoCommon::QueryPropertiesFlags;
  Check(f.queries.size() == 2 && f.queries[0].gpu_addr == 0x500 && f.queries[0].payload == 77 &&
            f.queries[0].flags == Flags::IsAFence && f.queries[1].flags == Flags::HasTimeout,
        "queries");
  write(MAXWELL3D_REG_INDEX(clear_report_value),
        static_cast<uint32_t>(Regs::ClearReport::ZPassPixelCount));
  f.DrainStream();
  Check(f.raster.resets ==
            std::vector<VideoCommon::QueryType>{VideoCommon::QueryType::ZPassPixelCount64},
        "counter reset");

  // Transform feedback reaches queries without a draw, and each start is a session
  constexpr uint32_t enable = MAXWELL3D_REG_INDEX(transform_feedback_enabled);
  f.ir_use_values = {0, VideoCommon::IR::FeedbackBit,
                     VideoCommon::IR::FeedbackBit | VideoCommon::IR::FeedbackSessionBit};
  f.ir_use_indices[MAXWELL3D_REG_INDEX(transform_feedback.controls)] = 1;
  f.ir_use_indices[MAXWELL3D_REG_INDEX(transform_feedback.controls) + 2] = 1;
  f.ir_use_indices[enable] = 2;
  write(enable, 1);
  write(MAXWELL3D_REG_INDEX(transform_feedback.controls) + 2, 16);
  query(Report::Operation::Release, true);
  f.DrainStream();
  const uint32_t session = f.graphics.feedback.session;
  Check(f.graphics.feedback.enabled == 1 && f.graphics.feedback.buffers[0].stride == 16, "transform feedback state");
  query(Report::Operation::Release, true);
  const size_t only_query = f.stream.Size();
  f.DrainStream();
  Check(only_query == 1 + sizeof(VideoCommon::IR::QueryCommand) / 4, "unchanged state sent again");
  write(enable, 0);
  write(enable, 1);
  f.FrontDraw({});
  f.DrainStream();
  Check(f.graphics.feedback.enabled == 1 && f.graphics.feedback.session != session, "a new session was lost");

  // Syncpoints
  write(MAXWELL3D_REG_INDEX(sync_info), 9);
  Fixture::DecodeSyncpoints syncpoints;
  f.decode_syncpoints = &syncpoints;
  write(MAXWELL3D_REG_INDEX(sync_info), 9);
  f.raster.syncs.clear();
  f.DrainStream();
  Check(f.raster.syncs.size() == 2 && f.raster.syncs[0].operation == SyncOperation::Signal &&
            f.raster.syncs[1].operation == SyncOperation::SignalAtDecode &&
            f.raster.syncs[1].value == 9 && syncpoints.increments == std::vector<uint32_t>{9},
        "syncpoint");

  // Render condition: its address alone matters only when it is read
  constexpr uint32_t mode = MAXWELL3D_REG_INDEX(render_enable.mode);
  constexpr uint32_t address = MAXWELL3D_REG_INDEX(render_enable.address_low);
  using Mode = VideoCommon::IR::Predicate::Mode;
  write(mode, static_cast<uint32_t>(Regs::RenderEnable::Mode::True));
  f.DrainStream();
  write(address, 0x700);
  write(mode, static_cast<uint32_t>(Regs::RenderEnable::Mode::IfEqual));
  f.DrainStream();
  write(address, 0x800);
  f.DrainStream();
  write(MAXWELL3D_REG_INDEX(render_enable_override),
        static_cast<uint32_t>(Regs::RenderEnable::Override::NeverRender));
  f.DrainStream();
  Check(f.conditions.size() == 4 && f.conditions[0].mode == Mode::Disabled &&
            f.conditions[1].mode == Mode::IfEqual && f.conditions[1].address == 0x700 &&
            f.conditions[2].address == 0x800 && f.conditions[3].mode == Mode::Never,
        "render conditions");

  // Only the last condition set before a command is evaluated, and the one of each command is
  f.conditions.clear();
  const size_t previous_clears = f.raster.clears.size();
  write(MAXWELL3D_REG_INDEX(render_enable_override),
        static_cast<uint32_t>(Regs::RenderEnable::Override::UseRenderEnable));
  write(mode, static_cast<uint32_t>(Regs::RenderEnable::Mode::IfNotEqual));
  write(address, 0x900);
  f.FrontClear(1);
  write(address, 0xA00);
  write(mode, static_cast<uint32_t>(Regs::RenderEnable::Mode::IfEqual));
  f.DrainStream();
  Check(f.raster.clears.size() == previous_clears + 1 && f.conditions.size() == 2 &&
            f.conditions[0].mode == Mode::IfNotEqual && f.conditions[0].address == 0x900 &&
            f.conditions[1].mode == Mode::IfEqual && f.conditions[1].address == 0xA00,
        "replaced render conditions");
  f.raster.clears.clear();

  f.FrontDrawTexture();
  f.FrontClear(2);
  f.DrainStream();
  Check(f.raster.texture_draws == 1 && f.raster.clears.size() == 1 &&
            f.raster.clears[0].layer_count == 2,
        "a clear or a texture draw was lost");
}

struct PrefetchEngine : Engines::EngineInterface {
  std::vector<std::string> &events;
  explicit PrefetchEngine(std::vector<std::string> &events_) : events(events_) {}
  void CallMethod(uint32_t, uint32_t, bool) override {}
  void CallMultiMethod(uint32_t, const uint32_t *, uint32_t, uint32_t) override {}
  bool prefetching = true;
  void StartUniformPrefetch() override {
    events.push_back("start");
    prefetching = true;
  }
  void RefreshUniformPrefetch() override {
    if (prefetching) {
      events.push_back("refresh");
    }
  }
  bool StopUniformPrefetch() override {
    events.push_back("stop");
    return std::exchange(prefetching, false);
  }
};

void UniformPrefetchStopTests() {
  std::vector<std::string> events;
  PrefetchEngine engine(events);
  Dma d;
  d.threaded = true;
  d.events = &events;
  d.maxwell3d_engine = &engine;
  const uint32_t high = uint32_t(BufferMethods::SemaphoreAddressHigh);
  const uint32_t operation = uint32_t(BufferMethods::SemaphoreOperation);
  std::vector<CommandHeader> c;
  Append(c, high, {0x1, 0x2000, 7, 0x2});
  Append(c, operation, {0x1, 0x8}, SubmissionMode::NonIncreasing);
  d.ProcessCommands(c);
  const std::vector<std::pair<uint32_t, uint32_t>> acquires{{operation, 0x1}, {operation, 0x8}};
  Check(d.acquire_checks == acquires, "an acquire skipped the check, or a release was checked");
  Check(d.front_puller_regs[high + 2] == 7 && d.front_puller_regs[operation] == 0x8,
        "the decode side lost a puller register");
  Check(events == std::vector<std::string>{"stop", "stop"}, "an unmet acquire kept prefetching");

  events.clear();
  d.ResumeUniformPrefetch();
  Check(events == std::vector<std::string>{"wait", "start"},
        "prefetch resumed before the GPU thread ran the acquire");
  events.clear();
  d.ResumeUniformPrefetch();
  Check(events == std::vector<std::string>{"start"}, "a met command list waited again");

  d.acquires_met = true;
  Append(c, operation, {0x4});
  events.clear();
  d.ProcessCommands(std::span(c).last(2));
  d.ResumeUniformPrefetch();
  Check(events == std::vector<std::string>{"refresh", "start"},
        "a met acquire stopped prefetch or kept the earlier copies");

  d.gpu.queue.idle = false;
  events.clear();
  d.ProcessCommands(std::span(c).last(2));
  d.ResumeUniformPrefetch();
  Check(events == std::vector<std::string>{"stop", "wait", "start"},
        "a semaphore met ahead of queued work kept prefetching");
  const uint32_t syncpoint = uint32_t(BufferMethods::SyncpointOperation);
  Append(c, syncpoint, {0x0});
  events.clear();
  d.ProcessCommands(std::span(c).last(2));
  d.ResumeUniformPrefetch();
  Check(events == std::vector<std::string>{"refresh", "start"},
        "a met syncpoint stopped prefetch or kept the earlier copies");
  d.gpu.queue.idle = true;

  d.acquires_met = false;
  engine.prefetching = false;
  d.ProcessCommands(std::span(c).last(2));
  events.clear();
  d.ResumeUniformPrefetch();
  Check(events == std::vector<std::string>{"start"}, "a channel that wasn't prefetching waited");
}

struct UploadEngine : Engines::EngineInterface {
  std::vector<uint32_t> calls;
  void CallMethod(uint32_t method, uint32_t, bool) override { calls.push_back(method); }
  void CallMultiMethod(uint32_t method, const uint32_t *, uint32_t, uint32_t) override { calls.push_back(method); }
};

void QueuedWritesTests() {
  using Kind = Dma::BackWrites::Kind;
  const auto is = [](const Dma::BackWrites &w, Kind kind, GPUVAddr address = 0, uint64_t size = 0) {
    return w.kind == kind && (kind != Kind::Range || (w.address == address && w.size == size));
  };
  Dma d;
  d.threaded = true;
  std::vector<CommandHeader> c;
  Append(c, uint32_t(BufferMethods::SemaphoreAddressHigh), {0x1, 0x2000});
  Append(c, uint32_t(BufferMethods::SemaphoreRelease), {5});
  d.ProcessCommands(c);
  Check(d.posted.size() == 1 && is(d.posted[0], Kind::Range, 0x100002000, 4),
        "a semaphore release did not declare its payload");
  struct Operation {
    std::vector<uint32_t> arguments;
    Kind kind;
    uint64_t size;
  };
  const std::array<Operation, 3> operations{{
      {{0x2}, Kind::Range, 16}, {{0x1}, Kind::Anywhere, 0}, {{0x2, 0x1}, Kind::Anywhere, 0}}};
  for (const Operation &operation : operations) {
    c.clear();
    d.posted.clear();
    c.push_back(Header(uint32_t(BufferMethods::SemaphoreOperation), uint32_t(operation.arguments.size()),
                       SubmissionMode::NonIncreasing));
    for (uint32_t v : operation.arguments)
      c.push_back(CommandHeader{v});
    d.ProcessCommands(c);
    Check(d.posted.size() == 1 && is(d.posted[0], operation.kind, 0x100002000, operation.size),
          "a semaphore operation declared the wrong writes");
  }
  for (const auto &[method, argument] :
       {std::pair{BufferMethods::RefCnt, 0U}, std::pair{BufferMethods::WaitForIdle, 0U},
        std::pair{BufferMethods::MemOpB, 0U}, std::pair{BufferMethods::SyncpointOperation, 1U}}) {
    c.clear();
    d.posted.clear();
    Append(c, uint32_t(method), {argument});
    d.ProcessCommands(c);
    Check(d.posted.size() == 1 && is(d.posted[0], Kind::Nothing),
          "a puller method that writes no memory made decode wait");
  }
  // The producer that releases an acquire may write the next entries first
  for (const auto &[method, argument] : {std::pair{BufferMethods::SemaphoreAcquire, 5U},
                                         std::pair{BufferMethods::SyncpointOperation, 0U}}) {
    c.clear();
    d.posted.clear();
    Append(c, uint32_t(method), {argument});
    d.ProcessCommands(c);
    Check(d.posted.size() == 1 && is(d.posted[0], Kind::Anywhere),
          "decode fetched past an acquire the GPU thread had not run");
  }
  c.clear();
  d.posted.clear();
  Append(c, uint32_t(BufferMethods::CRCCheck), {0});
  d.ProcessCommands(c);
  Check(d.posted.size() == 1 && is(d.posted[0], Kind::Anywhere),
        "an unknown puller method stopped waiting");

  for (const auto type : {Engines::EngineTypes::KeplerCompute, Engines::EngineTypes::KeplerMemory}) {
    UploadEngine engine;
    engine.execution_mask[0x6C] = engine.execution_mask[0x6D] = true;
    if (type == Engines::EngineTypes::KeplerCompute) {
      engine.execution_mask[0xAF] = true;
    }
    Dma e;
    e.threaded = true;
    e.subchannels[1] = &engine;
    e.subchannel_type[1] = type;
    const auto on_engine = [&c](uint32_t m, std::initializer_list<uint32_t> a,
                                SubmissionMode mode = SubmissionMode::Increasing) {
      c.push_back(Header(m, uint32_t(a.size()), mode, 1));
      for (uint32_t v : a)
        c.push_back(CommandHeader{v});
    };
    // Two lines of 0x30 bytes, 0x100 apart
    c.clear();
    on_engine(0x60, {0x30, 2, 0x1, 0x3000, 0x100});
    on_engine(0x6C, {1});
    on_engine(0x6D, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21,
                     22, 23, 24},
              SubmissionMode::NonIncreasing);
    e.ProcessCommands(c);
    Check(e.posted.size() == 2 && is(e.posted[0], Kind::Nothing) &&
              is(e.posted[1], Kind::Range, 0x100003000, 0x130),
          "a linear inline upload declared the wrong range");
    c.clear();
    e.posted.clear();
    on_engine(0x6C, {0});
    on_engine(0x6D, {1}, SubmissionMode::NonIncreasing);
    e.ProcessCommands(c);
    Check(e.posted.size() == 2 && is(e.posted[1], Kind::Anywhere),
          "a block linear inline upload stopped waiting");
    if (type == Engines::EngineTypes::KeplerCompute) {
      c.clear();
      e.posted.clear();
      on_engine(0xAF, {1});
      e.ProcessCommands(c);
      Check(e.posted.size() == 1 && is(e.posted[0], Kind::Nothing) && e.queued_dispatch,
            "a compute launch waited, or a SYNC_WAIT entry would not wait for it");
      // After a dispatch wrote commands read before it ran, or with the setting, every
      // launch is waited for
      for (int strict = 0; strict < 2; ++strict) {
        c.clear();
        e.posted.clear();
        e.queued_dispatch = false;
        e.strict_dispatch_wait = strict == 0;
        e.posted_dispatch = 0;
        Settings::strict_compute_ordering = strict == 1;
        on_engine(0xAF, {1});
        e.ProcessCommands(c);
        Check(e.posted.size() == 1 && is(e.posted[0], Kind::Anywhere) && !e.queued_dispatch &&
                  e.posted_dispatch == 0,
              "a strict compute launch did not wait");
      }
      e.strict_dispatch_wait = false;
      Settings::strict_compute_ordering = false;
    }
  }

  // MaxwellDMA declares its destination and its semaphore
  {
    using DmaRegs = Engines::MaxwellDMA::Regs;
    constexpr uint32_t launch = offsetof(DmaRegs, launch_dma) / 4;
    constexpr uint32_t offset_out = offsetof(DmaRegs, offset_out) / 4;
    constexpr uint32_t semaphore = offsetof(DmaRegs, semaphore) / 4;
    constexpr uint32_t dst_params = offsetof(DmaRegs, dst_params) / 4;
    constexpr uint32_t PitchDst = 1U << 8, MultiLine = 1U << 9, OneWordSemaphore = 1U << 3;
    UploadEngine engine;
    engine.execution_mask[launch] = true;
    Dma e;
    e.threaded = true;
    e.subchannels[2] = &engine;
    e.subchannel_type[2] = Engines::EngineTypes::MaxwellDMA;
    const auto on_engine = [&c](uint32_t m, std::initializer_list<uint32_t> a) {
      c.push_back(Header(m, uint32_t(a.size()), SubmissionMode::Increasing, 2));
      for (uint32_t v : a)
        c.push_back(CommandHeader{v});
    };
    const auto copy = [&](std::initializer_list<uint32_t> registers, uint32_t flags) {
      c.clear();
      e.posted.clear();
      // offset_out, pitch_in, pitch_out, line_length_in, line_count
      on_engine(offset_out, registers);
      on_engine(launch, {flags});
      e.ProcessCommands(c);
      Check(e.posted.size() == 1, "MaxwellDMA registers made decode wait");
      return e.posted.back();
    };
    // One line ignores line_count and stays in its GOBs
    Check(is(copy({0x1, 0x3010, 0, 0, 0x30, 0}, PitchDst), Kind::Range, 0x100003000, 0x200),
          "a one line copy declared the wrong range");
    Check(is(copy({0x1, 0x3010, 0, 0x100, 0x40, 4}, PitchDst | MultiLine), Kind::Range,
              0x100003010, 0x400),
          "a pitch copy declared the wrong range");
    Check(is(copy({0x1, 0x3010, 0, 0xFFFFFF00, 0x40, 4}, PitchDst | MultiLine), Kind::Anywhere),
          "a negative pitch copy stopped waiting");
    c.clear();
    on_engine(dst_params, {0x10, 0x100, 16, 1, 0, 0});
    on_engine(semaphore, {0x1, 0x5000});
    e.ProcessCommands(c);
    const Dma::BackWrites block = copy({0x1, 0x8000, 0, 0, 0x100, 16}, MultiLine | OneWordSemaphore);
    Check(is(block, Kind::Range, 0x100008000, 0x1000) && block.extra_address == 0x100005000 &&
              block.extra_size == 16,
          "a block linear copy with a semaphore declared the wrong ranges");
    Check(is(copy({0x1, 0x8000, 0, 0, 0, 16}, MultiLine | OneWordSemaphore), Kind::Range,
              0x100005000, 16),
          "an empty copy did not declare its semaphore");
    c.clear();
    on_engine(dst_params + 4, {1});
    e.ProcessCommands(c);
    Check(is(copy({0x1, 0x8000, 0, 0, 0x100, 16}, MultiLine), Kind::Anywhere),
          "a layered block linear copy stopped waiting");
  }

  // Fermi2D declares its destination surface
  {
    using BlitRegs = Engines::Fermi2D::Regs;
    constexpr uint32_t dst = offsetof(BlitRegs, dst) / 4;
    constexpr uint32_t rectangle = offsetof(BlitRegs, pixels_from_memory.dst_x0) / 4;
    constexpr uint32_t trigger = offsetof(BlitRegs, pixels_from_memory.src_y0) / 4 + 1;
    UploadEngine engine;
    engine.execution_mask[trigger] = true;
    Dma e;
    e.threaded = true;
    e.subchannels[3] = &engine;
    e.subchannel_type[3] = Engines::EngineTypes::Fermi2D;
    const auto on_engine = [&c](uint32_t m, std::initializer_list<uint32_t> a) {
      c.push_back(Header(m, uint32_t(a.size()), SubmissionMode::Increasing, 3));
      for (uint32_t v : a)
        c.push_back(CommandHeader{v});
    };
    const auto blit = [&](std::initializer_list<uint32_t> surface, std::initializer_list<uint32_t> rect) {
      c.clear();
      e.posted.clear();
      // format, linear, block, depth, layer, pitch, width, height, address
      on_engine(dst, surface);
      on_engine(rectangle, rect);
      on_engine(trigger, {0});
      e.ProcessCommands(c);
      Check(e.posted.size() == 1, "Fermi2D registers made decode wait");
      return e.posted.back();
    };
    Check(is(blit({0, 1, 0, 1, 0, 0x400, 0x100, 8, 0x1, 0x6000}, {0, 0, 0x100, 8}), Kind::Range,
              0x100006000, 0x3000),
          "a pitch blit declared the wrong range");
    // 64 pixels of up to 16 bytes, 16 lines of blocks two GOBs high
    Check(is(blit({0, 0, 0x10, 1, 0, 0, 64, 10, 0x1, 0x6000}, {0, 0, 64, 10}), Kind::Range,
              0x100006000, 0x4000),
          "a block linear blit declared the wrong range");
    Check(is(blit({0, 0, 0x10, 1, 0, 0, 64, 10, 0x1, 0x6000}, {0, 0, 64, 20}), Kind::Range,
              0x100006000, 0x8000),
          "a blit out of its surface declared the wrong range");
    Check(is(blit({0, 0, 0, 1, 1, 0, 64, 16, 0x1, 0x6000}, {0, 0, 64, 16}), Kind::Anywhere),
          "a layered blit stopped waiting");
  }
}

// Maxwell3D's unpublished write ranges, checked against a GP entry's device ranges
struct WriteRanges {
  struct Memory {
    // GPU 0x10000-0x20000 maps to device 0x900000; GPU 0x30000-0x31000 aliases its first page
    std::vector<std::pair<DAddr, std::size_t>> GetSubmappedDeviceRange(GPUVAddr a,
                                                                       std::size_t n) const {
      if (a >= 0x10000 && a + n <= 0x20000)
        return {{0x900000 + (a - 0x10000), n}};
      if (a >= 0x30000 && a + n <= 0x31000)
        return {{0x900000 + (a - 0x30000), n}};
      return {};
    }
  } memory_manager;
  bool stream_writes_memory{}, stream_writes_anywhere{};
  std::vector<std::pair<GPUVAddr, GPUVAddr>> stream_write_ranges;
  std::vector<std::pair<DAddr, DAddr>> device_write_ranges;
  size_t converted_write_ranges{};
  DAddr device_writes_begin{~DAddr{}};
  DAddr device_writes_end{};
  bool UnpublishedMayWrite(std::span<const std::pair<DAddr, std::size_t>> ranges);
  void ConvertWriteRanges();
  void ClearWriteRanges();
  void FrontMemoryWrite(GPUVAddr address, uint64_t size);
};
#include "writes.inc"

// Two subchannels bound to one MaxwellDMA engine keep their own register writes until each
// launches: the declared destination is the one the queued launch uses when it runs
struct CopyEngine : Engines::EngineInterface {
  std::array<uint32_t, 0x800> regs{};
  uint32_t launch{};
  std::vector<GPUVAddr> destinations;
  void CallMethod(uint32_t method, uint32_t argument, bool) override {
    regs[method] = argument;
    if (method == launch) {
      using Regs = Engines::MaxwellDMA::Regs;
      constexpr uint32_t offset_out = offsetof(Regs, offset_out) / 4;
      destinations.push_back((GPUVAddr{regs[offset_out]} << 32) | regs[offset_out + 1]);
    }
  }
  void CallMultiMethod(uint32_t method, const uint32_t *base, uint32_t amount, uint32_t) override {
    for (uint32_t i = 0; i < amount; ++i)
      CallMethod(method, base[i], true);
  }
};

// The decode side check of a fetched entry against the dispatches still queued
struct Probe {
  static constexpr unsigned FetchedAddressBits = 34;
  static constexpr unsigned FetchedPageBits = 12;
  mutable std::vector<uint64_t> fetched_pages =
      std::vector<uint64_t>((uint64_t{1} << (FetchedAddressBits - FetchedPageBits)) / 64);
  struct KnownPage {
    uint64_t page{~uint64_t{0}};
    uint64_t mapping_generation{};
    uint64_t compute_write_epoch{};
  };
  static constexpr size_t KnownPageCount = 1024;
  mutable std::vector<KnownPage> known_pages = std::vector<KnownPage>(KnownPageCount);
  mutable bool queued_dispatch{};
  mutable uint64_t launched_dispatches{};
  mutable std::atomic<uint64_t> completed_dispatches{};
  struct UnwaitedEntry {
    std::atomic<uint64_t> address{}, size{}, first{}, last{};
  };
  static constexpr size_t UnwaitedEntryCount = 2048;
  mutable std::array<UnwaitedEntry, UnwaitedEntryCount> unwaited_entries{};
  mutable std::atomic<uint64_t> unwaited_count{};
  struct Memory {
    uint64_t generation{};
    uint64_t MappingGeneration() const { return generation; }
    // GPU 0x10000 is device 0x200000
    std::vector<std::pair<DAddr, std::size_t>> GetSubmappedDeviceRange(GPUVAddr a, size_t s) const {
      return {{a + 0x1F0000, s}};
    }
  } memory_manager;
  struct Raster {
    std::vector<std::pair<DAddr, DAddr>> written;
    uint64_t epoch{};
    bool MayHaveComputeWrites(DAddr a, uint64_t s) {
      return std::ranges::any_of(written, [a, s](auto w) { return a < w.second && a + s > w.first; });
    }
    uint64_t ComputeWriteEpoch() { return epoch; }
  } raster;
  Raster *rasterizer = &raster;
  bool FetchesNewPages(DAddr, uint64_t) const;
  bool IsKnownPushbuffer(GPUVAddr, size_t) const;
  bool DispatchMayWrite(GPUVAddr, size_t, std::span<const std::pair<DAddr, std::size_t>>) const;
  void RecordUnwaitedEntry(GPUVAddr, size_t) const;
  bool UnwaitedEntryWritten(uint64_t) const;
};
#include "probe.inc"

void QueuedDispatchTests() {
  using Ranges = std::vector<std::pair<DAddr, std::size_t>>;
  Probe p;
  // A queued dispatch, an entry at GPU 0x10000 backed by device 0x200000
  const Ranges entry{{0x200000, 0x100}};
  p.queued_dispatch = true;
  // Fetched for the first time it may be the dispatch output
  Check(!p.IsKnownPushbuffer(0x10000, 0x100) && p.DispatchMayWrite(0x10000, 0x100, entry),
        "a first fetch did not wait for a queued dispatch");
  // Fetched before and never written by a dispatch, it is known
  Check(p.IsKnownPushbuffer(0x10000, 0x100) && !p.DispatchMayWrite(0x10000, 0x100, entry),
        "a pushbuffer no dispatch wrote waited");
  // A dispatch writes its page: the epoch changes and the history has it
  p.raster.written.push_back({0x200000, 0x201000});
  ++p.raster.epoch;
  Check(!p.IsKnownPushbuffer(0x10000, 0x100) && p.DispatchMayWrite(0x10000, 0x100, entry),
        "an entry a dispatch wrote before did not wait");
  Check(!p.IsKnownPushbuffer(0x10000, 0x100), "an entry a dispatch wrote was kept as known");
  // Without a queued dispatch nothing waits, but the pages are recorded
  const Ranges other{{0x400000, 0x80}};
  p.queued_dispatch = false;
  Check(!p.DispatchMayWrite(0x30000, 0x80, other), "an entry waited without a queued dispatch");
  p.queued_dispatch = true;
  Check(p.IsKnownPushbuffer(0x30000, 0x80) && !p.DispatchMayWrite(0x30000, 0x80, other),
        "an entry fetched without a queued dispatch was not recorded");
  // A remap forgets the known pages
  ++p.memory_manager.generation;
  Check(!p.IsKnownPushbuffer(0x30000, 0x80), "a remapped page was kept as known");
  Check(!p.DispatchMayWrite(0x30000, 0x80, other) && p.IsKnownPushbuffer(0x30000, 0x80),
        "a remapped clean page was not known again");
  // An entry over two pages is known only when both are
  const Ranges two{{0x400F80, 0x80}, {0x401000, 0x80}};
  Check(!p.IsKnownPushbuffer(0x30F80, 0x100) && p.DispatchMayWrite(0x30F80, 0x100, two),
        "an entry reaching a page fetched for the first time did not wait");
  Check(p.IsKnownPushbuffer(0x30F80, 0x100), "an entry over two known pages was not known");

  // Entry E at GPU 0x10000 (device 0x200000) is read while dispatch 1 is queued
  {
    // Dispatch 1 writes E: E was read too early
    Probe u;
    u.launched_dispatches = 1;
    u.RecordUnwaitedEntry(0x10000, 0x100);
    u.RecordUnwaitedEntry(0x50000, 0x100);
    Check(!u.UnwaitedEntryWritten(1), "entries no dispatch wrote were detected");
    u.raster.written.push_back({0x200000, 0x201000});
    Check(u.UnwaitedEntryWritten(1), "an earlier dispatch writing an entry read before it ran was missed");
  }
  {
    // E launches dispatch 2, which writes E's page for later: E was read in order
    Probe u;
    u.launched_dispatches = 1;
    u.RecordUnwaitedEntry(0x10000, 0x100);
    u.launched_dispatches = 2;
    Check(!u.UnwaitedEntryWritten(1), "a dispatch that wrote nothing was blamed");
    u.completed_dispatches = 1;
    u.raster.written.push_back({0x200000, 0x201000});
    Check(!u.UnwaitedEntryWritten(2), "a dispatch launched by the entry it writes was blamed");
  }
  {
    // Safe DMA: the queue ran before the read, nothing is recorded
    Probe u;
    u.launched_dispatches = 1;
    u.completed_dispatches = 1;
    u.RecordUnwaitedEntry(0x10000, 0x100);
    u.raster.written.push_back({0x200000, 0x201000});
    Check(u.unwaited_count == 0 && !u.UnwaitedEntryWritten(1),
          "an entry read after the queued dispatches ran was recorded");
  }
  {
    // Old entries leave the ring
    Probe w;
    w.launched_dispatches = 1;
    w.RecordUnwaitedEntry(0x10000, 0x100);
    for (int i = 0; i < 2100; ++i) {
      w.RecordUnwaitedEntry(0x60000 + i * 0x100, 0x100);
    }
    w.raster.written.push_back({0x200000, 0x201000});
    Check(!w.UnwaitedEntryWritten(1), "an entry overwritten in the ring was still checked");
  }

  // The buffer and image caches mark what a dispatch writes
  VideoCommon::ComputeWriteHistory history;
  history.Mark(0x200000, 0x2000);
  Check(history.Epoch() == 1 && history.MayHaveWrites(0x201FFF, 1) &&
            !history.MayHaveWrites(0x202000, 0x1000),
        "a dispatch write was not marked by page");
  history.Mark(0x200800, 0x100);
  history.Mark(0x200000, 0x2000);
  Check(history.Epoch() == 1, "marking written pages again changed the epoch");
  history.Mark(0x201000, 0x2000);
  Check(history.Epoch() == 2 && history.MayHaveWrites(0x202000, 0x1000),
        "a write reaching a new page did not change the epoch");
}

void SharedEngineTests() {
  using Kind = Dma::BackWrites::Kind;
  using Regs = Engines::MaxwellDMA::Regs;
  constexpr uint32_t launch = offsetof(Regs, launch_dma) / 4;
  constexpr uint32_t offset_out = offsetof(Regs, offset_out) / 4;
  constexpr uint32_t line_length_in = offsetof(Regs, line_length_in) / 4;
  constexpr uint32_t PitchDst = 1U << 8;
  CopyEngine engine;
  engine.launch = launch;
  engine.execution_mask[launch] = true;
  Dma d;
  d.threaded = true;
  d.defer = true;
  for (const uint32_t channel : {2U, 4U}) {
    d.subchannels[channel] = &engine;
    d.subchannel_type[channel] = Engines::EngineTypes::MaxwellDMA;
  }
  std::vector<CommandHeader> c;
  const auto on = [&c](uint32_t channel, uint32_t m, std::initializer_list<uint32_t> a) {
    c.push_back(Header(m, uint32_t(a.size()), SubmissionMode::Increasing, channel));
    for (uint32_t v : a)
      c.push_back(CommandHeader{v});
  };
  // A sets X, B sets Y, A launches, then B launches
  on(2, offset_out, {0x1, 0x3000});
  on(2, line_length_in, {0x40});
  on(4, offset_out, {0x1, 0x7000});
  on(4, line_length_in, {0x40});
  on(2, launch, {PitchDst});
  on(4, launch, {PitchDst});
  d.ProcessCommands(c);
  Check(d.posted.size() == 2 && d.posted[0].kind == Kind::Range && d.posted[1].kind == Kind::Range,
        "shared engine copies did not declare their ranges");
  d.RunQueued();
  Check(engine.destinations == std::vector<GPUVAddr>{0x100003000, 0x100007000},
        "the queued launches used unexpected registers");
  for (size_t i = 0; i < 2; ++i) {
    const GPUVAddr x = engine.destinations[i];
    Check(d.posted[i].address <= x && x < d.posted[i].address + d.posted[i].size,
          "a copy declared another subchannel's destination");
  }
}

void UnpublishedWritesTests() {
  WriteRanges w;
  using Ranges = std::vector<std::pair<DAddr, std::size_t>>;
  const auto may = [&w](DAddr a, std::size_t n) { return w.UnpublishedMayWrite(Ranges{{a, n}}); };
  w.FrontMemoryWrite(0x10100, 0x10);
  Check(!may(0x900100, 4), "a stream without memory writes made decode publish");
  w.stream_writes_memory = true;
  Check(may(0x900108, 4), "an unpublished write to the entry was missed");
  Check(!may(0x900110, 0x10), "a write next to the entry made decode publish");
  Check(!may(0x800000, 0x1000), "a write elsewhere made decode publish");
  // Contiguous with a converted range: kept apart so it is converted too
  w.FrontMemoryWrite(0x10110, 0x10);
  Check(may(0x900118, 4), "a write after a converted one was missed");
  Check(w.device_write_ranges.size() == 2, "a converted range was extended");
  // Written through another GPU mapping of the same device memory
  w.FrontMemoryWrite(0x30400, 8);
  Check(may(0x900400, 8), "a write through an aliased mapping was missed");
  Check(may(0x900000, 0x1000) && !may(0x901000, 0x1000), "bounds of the writes are wrong");
  w.stream_writes_anywhere = true;
  Check(may(0x800000, 4), "a stream that may write anywhere did not make decode publish");
  w.stream_writes_anywhere = false;
  w.ClearWriteRanges();
  Check(!may(0x900108, 4) && w.converted_write_ranges == 0, "cleared writes still made decode publish");
  w.FrontMemoryWrite(0x10200, 4);
  Check(may(0x900200, 4), "a write after a clear was missed");
}

void RegisterRunTests() {
  std::mt19937 rng{512};
  for (uint32_t control = 0; control < 4; ++control) {
    Fixture run, scalar;
    run.shadow_state.shadow_ram_control = scalar.shadow_state.shadow_ram_control =
        static_cast<Regs::ShadowRamControl>(control);
    for (uint32_t i = 0; i < 128; ++i) {
      run.shadow_state.reg_array[0x700 + i] = scalar.shadow_state.reg_array[0x700 + i] = rng();
    }
    for (size_t pass = 0; pass < 256; ++pass) {
      std::vector<CommandHeader> words(1 + rng() % 96);
      const uint32_t first = 0x700 + (rng() & 15);
      for (size_t i = 0; i < words.size(); ++i) {
        const bool same = pass % 3 == 0 || (pass % 3 == 1 && (rng() & 1));
        words[i].argument = same ? scalar.front_regs.reg_array[first + i] : rng();
      }
      run.PushMethodRun(first, words);
      for (size_t i = 0; i < words.size(); ++i)
        scalar.PushMethod(first + static_cast<uint32_t>(i), words[i].argument);
      Check(run.ir_dirty == scalar.ir_dirty && run.stream.Size() == scalar.stream.Size() &&
                std::equal(run.stream.Data(), run.stream.Data() + run.stream.Size(), scalar.stream.Data()),
            "SIMD packet differs from ordered register writes");
      Check(run.front_regs.reg_array == scalar.front_regs.reg_array &&
                run.shadow_state.reg_array == scalar.shadow_state.reg_array,
            "front or shadow register mismatch");
    }
  }
}

void Tests() {
  size_t cases = 0;
  for (uint32_t control = 0; control < 4; ++control) {
    for (size_t split = 1; split <= 24; ++split) {
      Fixture a, b;
      Dma d;
      BaselineDma ref;
      d.subchannels.fill(&a);
      ref.subchannels.fill(&b);
      for (size_t i = 0; i < Regs::NUM_REGS; ++i) {
        a.shadow_state.reg_array[i] = b.shadow_state.reg_array[i] = uint32_t(i * 3);
      }
      std::vector<CommandHeader> c;
      Append(c, MAXWELL3D_REG_INDEX(shadow_ram_control), {control});
      Append(c, 0x700, {1, 2, 3, 4, 5, 6});
      Append(c, 0x700, {1, 2, 3, 4, 5, 6});
      Append(c, 0x710, {7, 8, 9, 10}, SubmissionMode::IncreaseOnce);
      Append(c, MAXWELL3D_REG_INDEX(index_buffer.count), {1});
      Append(c, 0x720, {3, 4, 5}, SubmissionMode::NonIncreasing);
      c.push_back(Header(0x730, 33, SubmissionMode::Inline));
      Append(c, MAXWELL3D_REG_INDEX(draw.begin), {3});
      Append(c, MAXWELL3D_REG_INDEX(draw.end), {0});
      Append(c, MAXWELL3D_REG_INDEX(draw.end), {0});
      Append(c, 0xe00, {11, 12, 13}, SubmissionMode::IncreaseOnce);
      Append(c, MAXWELL3D_REG_INDEX(shadow_ram_control), {2});
      Append(c, 0x700, {99, 98, 97}, SubmissionMode::Increasing);
      Append(c, MAXWELL3D_REG_INDEX(index_buffer.count), {2});
      for (size_t i = 0; i < c.size(); i += split) {
        auto part = std::span(c).subspan(i, std::min(split, c.size() - i));
        d.ProcessCommands(part);
        ref.ProcessCommands(part);
      }
      Compare(a, b);
      Check(!a.observed.empty(), "queued executable methods did not run");
      Check(d.dma_state.method == ref.dma_state.method &&
                d.dma_state.method_count == ref.dma_state.method_count &&
                d.dma_state.non_incrementing == ref.dma_state.non_incrementing,
            "DMA continuation mismatch");
      ++cases;
    }
  }
  // Other engines retain deferred register delivery through the default
  // implementation.
  struct Other : Engines::EngineInterface {
    std::vector<std::pair<uint32_t, uint32_t>> writes;
    void CallMethod(uint32_t m, uint32_t a, bool) override { writes.emplace_back(m, a); }
    void CallMultiMethod(uint32_t, const uint32_t *, uint32_t, uint32_t) override {}
  } other;
  Dma d;
  d.subchannel_type.fill(Engines::EngineTypes::KeplerCompute);
  d.subchannels.fill(&other);
  std::vector<CommandHeader> c;
  Append(c, 0x700, {1, 2, 3});
  d.ProcessCommands(c);
  Check(other.writes.empty(), "other engine delivery changed");
  other.ConsumeSink();
  Check(other.writes.size() == 3, "other engine lost writes");
  // Count dispatches without instrumenting the timed production loops.
  struct Counting : Fixture {
    unsigned runs{}, drains{}, calls{};
    void PushMethodRun(uint32_t m, std::span<const CommandHeader> a) override {
      ++runs;
      Fixture::PushMethodRun(m, a);
    }
    void ConsumeSinkImpl() override {
      ++drains;
      Fixture::ConsumeSinkImpl();
    }
    void CallMethod(uint32_t m, uint32_t a, bool last) override {
      ++calls;
      Fixture::CallMethod(m, a, last);
    }
  } counted, original;
  Dma measured;
  BaselineDma old;
  measured.subchannels.fill(&counted);
  old.subchannels.fill(&original);
  std::vector<CommandHeader> run{Header(0x700, 64, SubmissionMode::Increasing)};
  for (uint32_t i = 0; i < 64; ++i)
    run.push_back(CommandHeader{i + 1});
  measured.ProcessCommands(run);
  old.ProcessCommands(run);
  Check(original.method_sink.size() == 64 && counted.method_sink.empty(),
        "queued writes were not eliminated");
  run.clear();
  Append(run, MAXWELL3D_REG_INDEX(index_buffer.count), {1});
  measured.ProcessCommands(run);
  old.ProcessCommands(run);
  Check(counted.runs == 1 && counted.drains == 0 && original.drains == 1 &&
            counted.calls == 1 && original.calls == 1,
        "virtual dispatch count changed unexpectedly");
  // Deterministic random register runs, executable boundaries and shadow
  // transitions.
  std::mt19937 rng(0x4e58454d);
  for (unsigned trial = 0; trial < 256; ++trial) {
    Fixture a, b;
    Dma d;
    BaselineDma ref;
    d.subchannels.fill(&a);
    ref.subchannels.fill(&b);
    std::vector<CommandHeader> c;
    for (unsigned block = 0; block < 32; ++block) {
      Append(c, MAXWELL3D_REG_INDEX(shadow_ram_control), {rng() % 4});
      const uint32_t first = 0x700 + rng() % 32, count = 1 + rng() % 32;
      c.push_back(
          Header(first, count,
                 static_cast<SubmissionMode>(std::array{1u, 3u, 5u}[rng() % 3]),
                 rng() % 8));
      for (uint32_t i = 0; i < count; ++i)
        c.push_back(CommandHeader{rng()});
      Append(c, MAXWELL3D_REG_INDEX(index_buffer.count), {rng() % 4});
    }
    for (size_t i = 0; i < c.size();) {
      size_t n = std::min<size_t>(1 + rng() % 17, c.size() - i);
      auto part = std::span(c).subspan(i, n);
      d.ProcessCommands(part);
      ref.ProcessCommands(part);
      i += n;
    }
    Compare(a, b);
    ++cases;
  }
  std::printf("%zu command-stream differential cases + default engine passed\n",
              cases);
}
template <class Pusher, class Engine = Fixture>
double Bench(size_t run, bool changed, uint32_t control) {
  Engine f;
  Pusher d;
  if constexpr (std::is_same_v<Engine, QueuedFixture>)
    d.subchannel_type.fill(Engines::EngineTypes::KeplerCompute);
  d.subchannels.fill(&f);
  f.shadow_state.shadow_ram_control =
      static_cast<Regs::ShadowRamControl>(control);
  std::vector<CommandHeader> c;
  c.push_back(Header(0x700, uint32_t(run), SubmissionMode::Increasing));
  for (size_t i = 0; i < run; ++i)
    c.push_back(CommandHeader{uint32_t(i + 1)});
  constexpr size_t loops = 200000;
  const auto start = std::chrono::steady_clock::now();
  for (size_t i = 0; i < loops; ++i) {
    if (changed)
      c[1].argument = uint32_t(i);
    d.ProcessCommands(c);
    f.ConsumeSink();
    f.DrainStream();
  }
  const auto end = std::chrono::steady_clock::now();
  Check(f.regs.reg_array[0x700] ==
            (control == 3 ? 0 : (changed ? uint32_t(loops - 1) : 1)),
        "benchmark result");
  return std::chrono::duration<double, std::nano>(end - start).count() / loops;
}

void ComputePayloadRereadTests() {
  struct ComputePayloadEngine : Engines::EngineInterface {
    std::vector<std::vector<uint32_t>> payloads;
    std::vector<bool> dirty_states;
    std::vector<GPUVAddr> segments;
    void CallMethod(uint32_t, uint32_t, bool) override {}
    void CallMultiMethod(uint32_t, const uint32_t *data, uint32_t amount, uint32_t) override {
      payloads.emplace_back(data, data + amount);
      dirty_states.push_back(current_dirty);
      segments.push_back(current_dma_segment);
      current_dirty = false;
    }
  };
  ComputePayloadEngine engine;
  engine.execution_mask[0x6D] = true;
  Dma d;
  d.threaded = true;
  d.defer = true;
  d.subchannels[1] = &engine;
  d.subchannel_type[1] = Engines::EngineTypes::KeplerCompute;

  // A compute parameter payload from its own GP entry is re-read and dirty-checked on the GPU
  // thread once queued work has run.
  d.dma_state = {.method = 0x6D,
                 .subchannel = 1,
                 .method_count = 3,
                 .dma_get = 0x5000,
                 .dma_word_offset = 0,
                 .non_incrementing = true,
                 .is_last_call = true};
  d.compute_payload_entry = true;
  std::vector<CommandHeader> entry{CommandHeader{1}, CommandHeader{2}, CommandHeader{3}};
  d.ProcessCommands(entry);
  Check(d.memory_manager.rereads == 0 && engine.payloads.empty(),
        "compute payload ran before the GPU thread");
  d.memory_manager.words[0x5000] = {10, 20, 30};
  d.memory_manager.dirty = true;
  d.RunQueued();
  Check(d.memory_manager.rereads == 1 && engine.payloads.size() == 1 &&
            engine.payloads[0] == std::vector<uint32_t>{10, 20, 30} &&
            engine.dirty_states == std::vector<bool>{true} &&
            engine.segments == std::vector<GPUVAddr>{0x5000},
        "compute payload was not re-read on the GPU thread");

  // A second ComputeInline later in the same GP entry (non-zero offset) keeps its decoded data.
  engine.payloads.clear();
  engine.dirty_states.clear();
  engine.segments.clear();
  d.memory_manager.rereads = 0;
  d.memory_manager.dirty = false;
  d.dma_state = {.method = 0x6D,
                 .subchannel = 1,
                 .method_count = 2,
                 .dma_get = 0x6000,
                 .dma_word_offset = 0,
                 .non_incrementing = true,
                 .is_last_call = true};
  d.compute_payload_entry = true;
  entry = {CommandHeader{1}, CommandHeader{2},
           Header(0x6D, 2, SubmissionMode::NonIncreasing, 1), CommandHeader{7}, CommandHeader{8}};
  d.ProcessCommands(entry);
  d.memory_manager.words[0x6000] = {70, 80};
  d.RunQueued();
  Check(d.memory_manager.rereads == 1 && engine.payloads.size() == 2 &&
            engine.payloads[0] == std::vector<uint32_t>{70, 80} &&
            engine.payloads[1] == std::vector<uint32_t>{7, 8} &&
            engine.dirty_states == std::vector<bool>{false, false},
        "a later ComputeInline in the same GP entry was re-read");

  // Inline compute payload in a normal GP entry is not re-read.
  engine.payloads.clear();
  d.memory_manager.rereads = 0;
  d.compute_payload_entry = false;
  entry = {Header(0x6D, 2, SubmissionMode::NonIncreasing, 1), CommandHeader{4}, CommandHeader{5}};
  d.ProcessCommands(entry);
  d.RunQueued();
  Check(d.memory_manager.rereads == 0 && engine.payloads.size() == 1 &&
            engine.payloads[0] == std::vector<uint32_t>{4, 5},
        "normal inline compute payload was unexpectedly re-read");
}

void TestCommandStream();
void QueueTests();
int main(int argc, char **) try {
  Tests();
  RegisterRunTests();
  MacroStreamTests();
  IrBlockTests();
  UniformPrefetchStopTests();
  QueuedWritesTests();
  QueuedDispatchTests();
  ComputePayloadRereadTests();
  SharedEngineTests();
  UnpublishedWritesTests();
  TestCommandStream();
  CommandTests();
  QueueTests();
  if (argc < 2)
    return 0;
  std::puts("run,changed,shadow,sample,baseline_ns,candidate_ns");
  for (size_t run : {1u, 4u, 16u, 64u}) {
    double before = Bench<BaselineDma, QueuedFixture>(run, false, 2),
           after = Bench<Dma, QueuedFixture>(run, false, 2);
    std::fprintf(stderr, "queued %zu %.3f %.3f\n", run, before, after);
  }
  for (uint32_t shadow : {0u, 1u, 2u, 3u})
    for (size_t run : {1u, 4u, 16u, 64u})
      for (bool changed : {false, true})
        for (int sample = 0; sample < 9; ++sample) {
          double before, after;
          if (sample % 2) {
            after = Bench<Dma>(run, changed, shadow);
            before = Bench<BaselineDma>(run, changed, shadow);
          } else {
            before = Bench<BaselineDma>(run, changed, shadow);
            after = Bench<Dma>(run, changed, shadow);
          }
          std::printf("%zu,%d,%u,%d,%.3f,%.3f\n", run, changed, shadow, sample,
                      before, after);
        }
} catch (const std::exception &error) {
  std::fprintf(stderr, "FAIL: %s\n", error.what());
  return 1;
}
