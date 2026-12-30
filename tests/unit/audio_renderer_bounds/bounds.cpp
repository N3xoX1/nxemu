// Audio renderer guest inputs that used to index or read out of bounds, and guest structures
// whose host layout did not match the documented offsets.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "core/audio/renderer/behavior/behavior_info.cpp"
#include "nxemu-audio/renderer/command/mix/depop_prepare.cpp"
#include "nxemu-audio/renderer/command/resample/resample.cpp"
#include "core/audio/renderer/effect/light_limiter.h"
#include "core/audio/renderer/effect/effect_context.cpp"
#include "core/audio/renderer/memory/memory_pool_info.cpp"
#include "core/audio/renderer/mix/mix_info.cpp"
#include "core/audio/renderer/nodes/edge_matrix.cpp"
#include "core/audio/renderer/performance/performance_manager.cpp"
#include "core/audio/renderer/sink/circular_buffer_sink_info.cpp"
#include "core/audio/renderer/sink/sink_info_base.cpp"
#include "core/audio/renderer/splitter/splitter_context.cpp"
#include "core/audio/renderer/splitter/splitter_destinations_data.cpp"
#include "core/audio/renderer/splitter/splitter_info.cpp"

namespace AudioCore::Renderer {
int attach_calls = 0;
bool PoolMapper::TryAttachBuffer(BehaviorInfo::ErrorInfo&, AddressInfo&, CpuAddr, uint64_t) const {
    attach_calls++;
    return true;
}
} // namespace AudioCore::Renderer

namespace {

using namespace AudioCore;
using namespace AudioCore::Renderer;

int failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

// Depop prepare reads its samples and its depop buffer from the processor's work buffer.
const CommandListProcessor& ProcessorFor(std::vector<int32_t>& workbuffer) {
    static CommandListProcessor processor;
    processor.workbuffer = reinterpret_cast<uint8_t*>(workbuffer.data());
    processor.workbuffer_size = workbuffer.size() * sizeof(int32_t);
    return processor;
}

// The samples start at the work buffer's beginning, the depop buffer at entry depop_start.
DepopPrepareCommand MakeDepop(size_t depop_start) {
    DepopPrepareCommand cmd{};
    cmd.previous_samples = 0;
    cmd.depop_buffer = depop_start * sizeof(int32_t);
    for (uint32_t i = 0; i < MaxMixBuffers; i++) {
        cmd.inputs[i] = static_cast<int16_t>(i);
    }
    return cmd;
}

void DepopProcess() {
    // Valid commands accumulate and clear exactly as before.
    std::vector<int32_t> work(MaxMixBuffers + 0x40);
    std::fill_n(work.begin(), MaxMixBuffers, 3);
    const int32_t* depop{work.data() + MaxMixBuffers};
    auto cmd{MakeDepop(MaxMixBuffers)};
    cmd.buffer_count = 4;
    cmd.inputs[1] = 0x20;
    cmd.Process(ProcessorFor(work));
    Check(depop[0] == 3 && depop[0x20] == 3 && depop[3] == 3, "depop adds valid inputs");
    Check(work[0] == 0 && work[3] == 0 && work[4] == 3, "depop clears used samples");

    // A count past MaxMixBuffers stops at the arrays' end.
    std::vector<int32_t> big_work(MaxMixBuffers + 8 + 0x40);
    std::fill_n(big_work.begin(), MaxMixBuffers + 8, 5);
    auto big{MakeDepop(MaxMixBuffers + 8)};
    big.buffer_count = 0xFFFFFFFF;
    big.Process(ProcessorFor(big_work));
    Check(big_work[MaxMixBuffers - 1] == 0, "depop processes up to MaxMixBuffers");
    Check(big_work[MaxMixBuffers] == 5, "depop does not read samples past MaxMixBuffers");
    std::string dump;
    big.Dump(ProcessorFor(big_work), dump);
    Check(dump.size() < 40 + MaxMixBuffers * 8, "depop dump stops at MaxMixBuffers");

    // Inputs marked -1 (outside the depop buffer) are skipped and keep their sample.
    std::vector<int32_t> skip_work(MaxMixBuffers + 0x40);
    std::fill_n(skip_work.begin(), MaxMixBuffers, 9);
    const int32_t* skip_depop{skip_work.data() + MaxMixBuffers};
    auto skip{MakeDepop(MaxMixBuffers)};
    skip.buffer_count = 2;
    skip.inputs[1] = -1;
    skip.Process(ProcessorFor(skip_work));
    Check(skip_depop[0] == 9 && skip_work[0] == 0, "depop keeps valid input next to -1");
    Check(skip_work[1] == 9, "depop skips a -1 input");
}

template <typename Impl>
void PerformanceBounds(uint32_t revision, bool version2) {
    BehaviorInfo behavior;
    behavior.SetUserLibRevision(revision);
    AudioRendererParameterInternal params{};
    params.voices = 2;
    params.sub_mixes = 1;
    params.sinks = 1;
    params.effects = 0;
    params.mixes = 8; // More in-use mixes than entries: the guest sets both freely.
    const uint64_t frame_size{
        PerformanceManager::GetRequiredBufferSizeForPerformanceMetricsPerFrame(behavior, params)};
    const uint32_t entries{params.voices + params.effects + params.sinks + params.sub_mixes + 1};

    // One frame plus a canary area after it.
    std::vector<uint8_t> work(frame_size * 2 + 0x100, 0);
    const uint64_t work_size{frame_size * 2};
    std::memset(work.data() + work_size, 0xA5, 0x100);
    MemoryPoolInfo pool{MemoryPoolInfo::Location::DSP};
    pool.SetCpuAddress(0x10000, std::numeric_limits<uint64_t>::max() / 2);
    pool.SetDspAddress(0x10000);

    Impl impl;
    impl.Initialize(work, work_size, params, behavior, pool);

    PerformanceEntryAddresses addresses{};
    uint32_t accepted{0};
    for (uint32_t i = 0; i < entries + 8; i++) {
        accepted += impl.GetNextEntry(addresses, PerformanceEntryType::SubMix, 0) ? 1 : 0;
    }
    Check(accepted == entries, "performance entries stop at the entry buffer size");

    uint32_t details{0};
    for (uint32_t i = 0; i < PerformanceManager::MaxDetailEntries + 8; i++) {
        details += impl.GetNextEntry(addresses, PerformanceDetailType::Unk1,
                                     PerformanceEntryType::Voice, 0)
                       ? 1
                       : 0;
    }
    Check(details == PerformanceManager::MaxDetailEntries,
          "performance details stop at MaxDetailEntries");
    if (version2) {
        uint32_t* unk{};
        Check(!impl.GetNextEntry(addresses, &unk, PerformanceSysDetailType::PcmInt16, 0),
              "system details stop at MaxDetailEntries");
    }

    bool canary{true};
    for (uint64_t i = work_size; i < work.size(); i++) {
        canary &= work[i] == 0xA5;
    }
    Check(canary, "performance writes stay inside the work buffer");

    // The next frame starts empty and accepts entries again.
    impl.TapFrame(false, 0, 0);
    Check(impl.GetNextEntry(addresses, PerformanceEntryType::Voice, 0),
          "a new frame accepts entries");
}

int32_t ResampleFirst(float ratio, SrcQuality quality) {
    constexpr std::array<int16_t, 16> impulse{0, 16384};
    Common::FixedPoint<49, 15> fraction{};
    std::array<int32_t, 1> output{};
    Resample(output, impulse, ratio, fraction, 1, quality);
    return output[0];
}

void ResampleRatios() {
    // A non-positive ratio plays nothing and keeps the read position.
    for (const float ratio : {-0.5f, -1.0f, -2.0f, 0.0f}) {
        for (const auto quality : {SrcQuality::Low, SrcQuality::Medium, SrcQuality::High}) {
            std::array<int16_t, 64> input{};
            input.fill(1000);
            std::array<int32_t, 32> output{};
            output.fill(0x1234);
            Common::FixedPoint<49, 15> fraction{0.25f};
            Resample(output, input, ratio, fraction, static_cast<uint32_t>(output.size()), quality);
            bool untouched{true};
            for (const int32_t value : output) {
                untouched &= value == 0x1234;
            }
            Check(untouched, "non-positive ratio leaves the output untouched");
            Check(fraction == Common::FixedPoint<49, 15>{0.25f}, "non-positive ratio keeps fraction");
        }
    }

    // A positive ratio still reads forwards and writes every sample.
    std::array<int16_t, 64> input{};
    for (size_t i = 0; i < input.size(); i++) {
        input[i] = static_cast<int16_t>(i * 100);
    }
    std::array<int32_t, 32> output{};
    Common::FixedPoint<49, 15> fraction{};
    Resample(output, input, 1.0f, fraction, static_cast<uint32_t>(output.size()), SrcQuality::Low);
    Check(output[10] != 0 && output[31] > output[10], "positive ratio resamples forwards");
}

void ResampleFilterChoice() {
    // Medium quality picks the widest filter when it does not downsample, a narrower one for
    // a small downsample and the narrowest one for a large downsample. With an impulse at
    // fraction 0 the output is the filter's centre tap.
    Check(ResampleFirst(1.0f, SrcQuality::Medium) == 16319, "ratio 1.0 uses the widest filter");
    Check(ResampleFirst(0.5f, SrcQuality::Medium) == 16319, "upsampling uses the widest filter");
    Check(ResampleFirst(1.25f, SrcQuality::Medium) == 13143, "ratio 1.25 uses the middle filter");
    Check(ResampleFirst(1.3f, SrcQuality::Medium) == 9713, "ratio 1.3 uses the narrow filter");
    // The widest filter keeps the level of a signal that is not resampled.
    std::array<int16_t, 64> input{};
    input.fill(10000);
    std::array<int32_t, 32> output{};
    Common::FixedPoint<49, 15> fraction{};
    Resample(output, input, 1.0f, fraction, static_cast<uint32_t>(output.size()), SrcQuality::Medium);
    Check(std::abs(output[16] - 10000) <= 40, "ratio 1.0 keeps a constant level");
}

void Layouts() {
    Check(offsetof(LightLimiterInfo::ParameterVersion1, sample_rate) == 0x10,
          "light limiter sample_rate at 0x10");
    Check(offsetof(LightLimiterInfo::ParameterVersion1, processing_mode) == 0x43,
          "light limiter v1 processing_mode at 0x43");
    Check(offsetof(LightLimiterInfo::ParameterVersion2, processing_mode) == 0x43,
          "light limiter v2 processing_mode at 0x43");
    Check(sizeof(LightLimiterInfo::ProcessingMode) == 1, "light limiter mode is one byte");
    Check(offsetof(SinkInfoBase::CircularBufferInParameter, format) == 0x18,
          "circular format at 0x18");
    Check(offsetof(SinkInfoBase::CircularBufferInParameter, inputs) == 0x1C,
          "circular inputs at 0x1C");
    Check(sizeof(SinkInfoBase::CircularBufferInParameter) == 0x28, "circular parameter size");
    Check(offsetof(SinkInfoBase::InParameter, circular_buffer) == 0x20,
          "circular parameter at 0x20");
}

void CircularSinkUpdate() {
    alignas(PoolMapper) static std::array<std::byte, sizeof(PoolMapper)> mapper_storage{};
    const auto& mapper{*reinterpret_cast<const PoolMapper*>(mapper_storage.data())};

    CircularBufferSinkInfo sink;
    SinkInfoBase::InParameter in{};
    in.type = SinkInfoBase::Type::CircularBufferSink;
    in.in_use = true;
    in.node_id = 7;
    in.circular_buffer.cpu_address = 0x1000;
    in.circular_buffer.size = 0x800;
    in.circular_buffer.input_count = 2;
    in.circular_buffer.inputs = {4, 5, 0, 0, 0, 0};
    // Bytes of the guest layout: format at 0x18, inputs at 0x1C.
    uint8_t* raw{reinterpret_cast<uint8_t*>(&in.circular_buffer)};
    Check(raw[0x1C] == 4 && raw[0x1D] == 5, "circular inputs at guest offset 0x1C");

    BehaviorInfo::ErrorInfo error{};
    SinkInfoBase::OutStatus out{};
    attach_calls = 0;
    sink.Update(error, out, in, mapper);
    Check(sink.IsUsed(), "a used circular sink becomes active");
    Check(attach_calls == 1, "a newly used circular sink attaches its buffer");
    auto& stored{*reinterpret_cast<SinkInfoBase::CircularBufferInParameter*>(sink.GetParameter())};
    Check(stored.inputs[0] == 4 && stored.inputs[1] == 5, "circular sink keeps its inputs");

    // Same state again: no new attach.
    sink.Update(error, out, in, mapper);
    Check(attach_calls == 1, "an unchanged circular sink does not attach again");

    in.in_use = false;
    sink.Update(error, out, in, mapper);
    Check(!sink.IsUsed(), "an unused circular sink becomes inactive");
}

// A mix that plays into a splitter gets an edge to each destination that is a mix, and nothing is
// written for the ids that are not.
void SplitterEdges() {
    constexpr uint32_t MixCount = 4;
    EdgeMatrix edges;
    edges.Initialize({}, 0, MixCount);

    BehaviorInfo behavior;
    behavior.SetUserLibRevision(CurrentRevision);
    AudioRendererParameterInternal params{};
    params.splitter_infos = 1;
    params.splitter_destinations = 5;
    std::vector<uint8_t> work(0x1000);
    WorkbufferAllocator allocator{work, work.size()};
    SplitterContext context;
    Check(context.Initialize(behavior, params, allocator), "the splitter fits");

    const std::array<int32_t, 5> destination_ids{2, 4, -1, UnusedMixId, 3};
    for (uint32_t i = 0; i < destination_ids.size(); i++) {
        SplitterDestinationData::InParameter in{};
        in.magic = GetSplitterSendDataMagic();
        in.id = static_cast<int32_t>(i);
        in.mix_id = static_cast<uint32_t>(destination_ids[i]);
        in.in_use = true;
        context.GetData(i).Update(in, false);
        context.GetData(i).SetNext(i + 1 < destination_ids.size() ? &context.GetData(i + 1)
                                                                  : nullptr);
    }
    context.GetInfo(0).SetDestinations(&context.GetData(0));
    context.GetInfo(0).SetDestinationCount(static_cast<uint32_t>(destination_ids.size()));

    std::array<int32_t, 1> effect_order{};
    MixInfo mix{effect_order, 0, behavior};
    mix.mix_id = 1;
    MixInfo::InParameter in{};
    in.dest_mix_id = UnusedMixId;
    in.dest_splitter_id = 0;
    Check(mix.UpdateConnection(edges, in, context), "a new splitter changes the mix");
    for (uint32_t from = 0; from < MixCount; from++) {
        for (uint32_t to = 0; to < MixCount; to++) {
            Check(edges.Connected(from, to) == (from == 1 && (to == 2 || to == 3)),
                  "only the destinations that exist are connected");
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    // An optional section name runs only that section.
    const std::string only{argc > 1 ? argv[1] : ""};
    const auto run = [&](const char* name) { return only.empty() || only == name; };
    if (run("depop")) {
        DepopProcess();
    }
    if (run("performance")) {
        PerformanceBounds<PerformanceManagerImpl<
            PerformanceVersion::Version1, PerformanceFrameHeaderVersion1,
            PerformanceEntryVersion1, PerformanceDetailVersion1>>(1, false);
        PerformanceBounds<PerformanceManagerImpl<
            PerformanceVersion::Version2, PerformanceFrameHeaderVersion2,
            PerformanceEntryVersion2, PerformanceDetailVersion2>>(CurrentRevision, true);
    }
    if (run("resample")) {
        ResampleRatios();
    }
    if (run("filter")) {
        ResampleFilterChoice();
    }
    if (run("layout")) {
        Layouts();
    }
    if (run("circular")) {
        CircularSinkUpdate();
    }
    if (run("splitter")) {
        SplitterEdges();
    }
    if (failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::puts("audio renderer bounds: OK");
    return 0;
}
