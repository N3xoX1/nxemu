// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/capture/gpu_capture.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

#include "common/zstd_compression.h"
#include "module_common/log.h"
#include "yuzu_video_core/capture/gpu_capture_state.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/host1x/host1x.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace VideoCapture {

namespace {

constexpr size_t ChunkLimit = 8u << 20;      // Raw bytes per compressed chunk
constexpr size_t MemDiffRecordLimit = 4u << 20; // Payload bytes per MemDiff record

uint64_t EnvU64(const char* name, uint64_t fallback) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0') {
        return fallback;
    }
    return std::strtoull(value, nullptr, 0);
}

} // namespace

Recorder::Recorder(Tegra::MaxwellDeviceMemoryManager& smmu_, std::ofstream&& file_,
                   uint64_t max_frames_)
    : smmu{smmu_}, file{std::move(file_)}, max_frames{max_frames_} {
    chunk.reserve(ChunkLimit + MemDiffRecordLimit);
}

void Recorder::StartFromEnvironment(Tegra::MaxwellDeviceMemoryManager& smmu, uint64_t program_id) {
    std::scoped_lock lock{mutex};
    const char* path = std::getenv("NXEMU_GPU_CAPTURE");
    if (path == nullptr || *path == '\0' || instance != nullptr) {
        return;
    }
    const char* start = std::getenv("NXEMU_GPU_CAPTURE_START");
    const std::string start_mode = start != nullptr ? start : "boot";
    const bool interactive = start_mode == "interactive";
    if (interactive) {
        std::error_code ec;
        if (std::filesystem::exists(std::filesystem::u8path(path), ec) || ec) {
            return; // A game restart must not truncate an earlier capture.
        }
    }
    std::ofstream file{std::filesystem::u8path(path), std::ios::binary | std::ios::trunc};
    if (!file) {
        LOG_ERROR(Render, "GPU capture: cannot open {}", path);
        return;
    }
    FileHeader header{};
    std::memcpy(header.magic, FileMagic, sizeof(FileMagic));
    header.version = FormatVersion;
    header.header_size = sizeof(FileHeader);
    header.program_id = program_id;
    header.physical_size = smmu.PhysicalSize();
    header.page_bits = static_cast<uint32_t>(Tegra::MaxwellDeviceMemoryManager::PageBits());
    std::snprintf(header.build, sizeof(header.build), "%s", __DATE__ " " __TIME__);
    const bool hot = !start_mode.empty() && start_mode != "boot";
    if (hot) {
        header.flags |= FlagHotStart;
    }
    file.write(reinterpret_cast<const char*>(&header), sizeof(header));

    const uint64_t max_frames = EnvU64("NXEMU_GPU_CAPTURE_FRAMES", 600);
    instance.reset(new Recorder(smmu, std::move(file), max_frames));
    instance->interactive = interactive;
    instance->file_bytes = sizeof(header);
    instance->output_path = path;
    std::error_code done_ec;
    std::filesystem::remove(std::filesystem::u8path(std::string{path} + ".done"), done_ec);
    if (hot) {
        instance->waiting = true;
        instance->trigger_file = std::string{path} + ".start";
        if (start_mode.rfind("frame:", 0) == 0) {
            instance->start_frame = std::strtoull(start_mode.c_str() + 6, nullptr, 0);
        }
        std::error_code ec;
        std::filesystem::remove(std::filesystem::u8path(instance->trigger_file), ec);
    }
    snapshot_pending.store(hot, std::memory_order_release);
    active.store(true, std::memory_order_release);
    LOG_INFO(Render, "GPU capture: recording to {} ({} frames, {} MiB backing, start {})", path,
             max_frames, header.physical_size >> 20, start_mode);
}

void Recorder::Shutdown() {
    std::scoped_lock lock{mutex};
    if (!instance) {
        return;
    }
    active.store(false, std::memory_order_release);
    if (instance->frame_count == 0 && !instance->finished) {
        // Startup probes also load and unload the video module before a game starts.
        LOG_INFO(Render, "GPU capture: no frame before shutdown, restarting with the next start");
        if (instance->interactive) {
            instance->file.close();
            std::error_code ec;
            std::filesystem::remove(std::filesystem::u8path(instance->output_path), ec);
        }
    } else {
        instance->Finish();
    }
    snapshot_pending.store(false, std::memory_order_release);
    instance.reset();
}

void Recorder::BeginRecord(Rec type) {
    record_start = chunk.size();
    RecordHeader header{static_cast<uint16_t>(type), 0, 0};
    Append(&header, sizeof(header));
}

void Recorder::Append(const void* data, size_t size) {
    if (size == 0) {
        return;
    }
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    chunk.insert(chunk.end(), bytes, bytes + size);
}

void Recorder::EndRecord() {
    const uint32_t size =
        static_cast<uint32_t>(chunk.size() - record_start - sizeof(RecordHeader));
    std::memcpy(chunk.data() + record_start + offsetof(RecordHeader, size), &size, sizeof(size));
    ++record_count;
    if (chunk.size() >= ChunkLimit) {
        FlushChunk();
    }
}

void Recorder::WriteParts(Rec type, std::initializer_list<std::pair<const void*, size_t>> parts) {
    if (finished) {
        return;
    }
    BeginRecord(type);
    for (const auto& [data, size] : parts) {
        Append(data, size);
    }
    EndRecord();
}

void Recorder::FlushChunk() {
    if (chunk.empty()) {
        return;
    }
    const std::vector<uint8_t> compressed =
        Common::Compression::CompressDataZSTD(chunk.data(), chunk.size(), 3);
    if (compressed.empty()) {
        file.setstate(std::ios::failbit);
        chunk.clear();
        return;
    }
    const ChunkHeader header{static_cast<uint32_t>(compressed.size()),
                             static_cast<uint32_t>(chunk.size())};
    file.write(reinterpret_cast<const char*>(&header), sizeof(header));
    file.write(reinterpret_cast<const char*>(compressed.data()),
               static_cast<std::streamsize>(compressed.size()));
    file_bytes += sizeof(header) + compressed.size();
    chunk.clear();
}

void Recorder::DiffMemory() {
    if (!Recording()) {
        return;
    }
    constexpr size_t page_bits = Tegra::MaxwellDeviceMemoryManager::PageBits();
    constexpr size_t page_size = size_t{1} << page_bits;
    const uint8_t* const base = smmu.PhysicalBase();
    const size_t page_count = static_cast<size_t>(smmu.PhysicalSize() >> page_bits);
    if (shadow.size() < page_count) {
        shadow.resize(page_count);
    }

    static constexpr std::array<uint8_t, page_size> zero_page{};
    bool open = false;
    size_t payload = 0;
    alignas(64) uint8_t snapshot[page_size];
    for (size_t page = 0; page < page_count; ++page) {
        if (!smmu.IsPhysicalPageMapped(page)) {
            continue;
        }
        const uint8_t* const current = base + (page << page_bits);
        std::unique_ptr<uint8_t[]>& old = shadow[page];
        if (std::memcmp(current, old ? old.get() : zero_page.data(), page_size) == 0) {
            continue;
        }
        if (!old) {
            old = std::make_unique<uint8_t[]>(page_size);
        }
        // One stable copy: guest cores may write the page while it is scanned
        std::memcpy(snapshot, current, page_size);
        uint8_t* const previous = old.get();
        size_t i = 0;
        while (i < page_size) {
            if (snapshot[i] == previous[i]) {
                ++i;
                continue;
            }
            // Emit only contiguous changed bytes: merging across unchanged gaps would cause
            // replay to overwrite and invalidate bytes the GPU wrote in the gap.
            const size_t start = i;
            while (i < page_size && snapshot[i] != previous[i]) {
                ++i;
            }
            const uint32_t length = static_cast<uint32_t>(i - start);
            const size_t run_bytes = sizeof(uint64_t) + sizeof(uint32_t) + length;
            if (open && payload + run_bytes > MemDiffRecordLimit) {
                EndRecord();
                open = false;
            }
            if (!open) {
                BeginRecord(Rec::MemDiff);
                open = true;
                payload = 0;
            }
            const uint64_t address = (static_cast<uint64_t>(page) << page_bits) + start;
            Append(&address, sizeof(address));
            Append(&length, sizeof(length));
            Append(snapshot + start, length);
            std::memcpy(previous + start, snapshot + start, length);
            payload += run_bytes;
            diff_bytes += length;
        }
    }
    if (open) {
        EndRecord();
    }
}

void Recorder::WriteMemoryMap(uint64_t address, uint64_t virtual_address, uint64_t size,
                              uint64_t asid, bool track) {
    if (finished) {
        return;
    }
    constexpr size_t page_bits = Tegra::MaxwellDeviceMemoryManager::PageBits();
    constexpr uint64_t page_size = uint64_t{1} << page_bits;
    struct Run {
        uint64_t first_page_offset;
        uint64_t physical_address;
        uint64_t pages;
    };
    std::vector<Run> runs;
    const uint64_t pages = (size + page_size - 1) >> page_bits;
    for (uint64_t index = 0; index < pages; ++index) {
        const uint64_t physical =
            smmu.GetPhysicalRawAddressFromDAddr(address + (index << page_bits)) & ~(page_size - 1);
        if (!runs.empty()) {
            Run& run = runs.back();
            const bool continues = run.physical_address == 0
                                       ? physical == 0
                                       : physical == run.physical_address + (run.pages << page_bits);
            if (continues) {
                ++run.pages;
                continue;
            }
        }
        runs.push_back(Run{index, physical, 1});
    }
    const uint8_t track_byte = track ? 1 : 0;
    const uint32_t run_count = static_cast<uint32_t>(runs.size());
    WriteParts(Rec::Host1xMemoryMap, {{&address, sizeof(address)},
                                      {&virtual_address, sizeof(virtual_address)},
                                      {&size, sizeof(size)},
                                      {&asid, sizeof(asid)},
                                      {&track_byte, sizeof(track_byte)},
                                      {&run_count, sizeof(run_count)},
                                      {runs.data(), runs.size() * sizeof(Run)}});
}

void Recorder::FrameDone() {
    if (!Recording()) {
        return;
    }
    const uint64_t now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    Write(Rec::Frame, frame_count, now);
    ++frame_count;
    if (frame_count % 60 == 0) {
        LOG_INFO(Render, "GPU capture: {} frames, {} MiB guest memory journaled, {} MiB file",
                 frame_count, diff_bytes >> 20, file_bytes >> 20);
    }
    if (frame_count >= max_frames) {
        Finish();
    }
}

void Recorder::Finish() {
    if (finished) {
        return;
    }
    const uint64_t count = record_count + 1;
    Write(Rec::End, count);
    FlushChunk();
    file.flush();
    file.close();
    finished = true;
    active.store(false, std::memory_order_release);
    std::vector<std::unique_ptr<uint8_t[]>>{}.swap(shadow);
    std::vector<uint8_t>{}.swap(chunk);
    if (!file) {
        LOG_ERROR(Render, "GPU capture: failed to write {}", output_path);
        if (interactive) {
            std::ofstream{std::filesystem::u8path(output_path + ".error")};
        }
        return;
    }
    LOG_INFO(Render, "GPU capture finished: {} frames, {} records, {} MiB file", frame_count,
             record_count, file_bytes >> 20);
    // Marker for scripts waiting on the capture (the log file is written late)
    std::ofstream{std::filesystem::u8path(output_path + ".done")} << frame_count << '\n';
}

bool Recorder::PollTrigger() {
    if (!Waiting()) {
        return false;
    }
    ++waited_frames;
    if (start_frame != 0) {
        return waited_frames >= start_frame;
    }
    std::error_code ec;
    if (std::filesystem::exists(std::filesystem::u8path(trigger_file), ec)) {
        std::filesystem::remove(std::filesystem::u8path(trigger_file), ec);
        return true;
    }
#ifdef _WIN32
    const auto down = [](int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; };
    if (!interactive && down(VK_CONTROL) && down(VK_SHIFT) && down(VK_F12)) {
        return true;
    }
#endif
    return false;
}

bool Recorder::IncrementBeforeSnapshot(Tegra::Host1x::SyncpointManager& syncpoints, uint32_t id) {
    if (!snapshot_pending.load(std::memory_order_acquire)) {
        return false;
    }
    std::scoped_lock lock{snapshot_mutex};
    if (!snapshot_pending.load(std::memory_order_relaxed)) {
        return false;
    }
    syncpoints.IncrementGuest(id);
    syncpoints.IncrementHost(id);
    return true;
}

void Recorder::StartHot(Tegra::GPU& gpu) {
    if (!Waiting()) {
        return;
    }
    LOG_INFO(Render, "GPU capture: hot start after {} frames, saving GPU state", waited_frames);
    const std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();
    std::vector<uint8_t> syncpoints;
    std::vector<std::pair<int32_t, std::vector<uint8_t>>> channels;
    gpu.RunOnGpuThread([&] {
        // GPU results the guest has not read back yet are part of the start state
        gpu.FlushAllToGuest();
        for (const std::shared_ptr<Tegra::Control::ChannelState>& channel : gpu.ChannelStates()) {
            if (!channel->initialized || !channel->maxwell_3d) {
                continue;
            }
            std::vector<uint8_t> state;
            StateAccess::SaveChannel(*channel, state);
            channels.emplace_back(channel->bind_id, std::move(state));
        }
        std::scoped_lock lock{snapshot_mutex};
        StateAccess::SaveSyncpoints(gpu.Host1x().GetSyncpointManager(), syncpoints);
        snapshot_pending.store(false, std::memory_order_release);
    });
    WriteParts(Rec::SyncpointState, {{syncpoints.data(), syncpoints.size()}});
    for (const auto& [bind_id, state] : channels) {
        WriteParts(Rec::ChannelState, {{&bind_id, sizeof(bind_id)}, {state.data(), state.size()}});
    }
    waiting = false;
    // The first diff against the zero shadow is the full memory snapshot
    DiffMemory();
    const std::chrono::milliseconds::rep ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                              begin)
            .count();
    LOG_INFO(Render, "GPU capture: start state of {} channels, {} MiB memory, in {} ms",
             channels.size(), diff_bytes >> 20, ms);
}

} // namespace VideoCapture
