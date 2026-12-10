// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/capture/gpu_capture.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

#include "yuzu_common/logging/log.h"
#include "yuzu_common/zstd_compression.h"

namespace VideoCapture {

namespace {

constexpr size_t ChunkLimit = 8u << 20;      // Raw bytes per compressed chunk
constexpr size_t MemDiffRecordLimit = 4u << 20; // Payload bytes per MemDiff record
constexpr size_t RunMergeGap = 32;            // Equal bytes kept inside a run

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
    const char* path = std::getenv("NXEMU_GPU_CAPTURE");
    if (path == nullptr || *path == '\0' || instance != nullptr) {
        return;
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
    file.write(reinterpret_cast<const char*>(&header), sizeof(header));

    const uint64_t max_frames = EnvU64("NXEMU_GPU_CAPTURE_FRAMES", 600);
    instance.reset(new Recorder(smmu, std::move(file), max_frames));
    instance->file_bytes = sizeof(header);
    active.store(instance.get(), std::memory_order_release);
    LOG_INFO(Render, "GPU capture: recording to {} ({} frames, {} MiB backing)", path, max_frames,
             header.physical_size >> 20);
}

void Recorder::Shutdown() {
    Recorder* recorder = instance.get();
    if (recorder == nullptr) {
        return;
    }
    active.store(nullptr, std::memory_order_release);
    {
        auto lock = recorder->Lock();
        if (recorder->frame_count == 0 && !recorder->finished) {
            // The video module also starts and stops before a game runs (startup checks):
            // drop that capture so the game's own start records into the file again
            recorder->finished = true;
            recorder->file.close();
            LOG_INFO(Render, "GPU capture: no frame before shutdown, restarting with the next start");
        } else {
            recorder->Finish();
        }
    }
    // Callers may still hold the pointer from Active(): the object lives until process exit
    static_cast<void>(instance.release());
}

void Recorder::BeginRecord(Rec type) {
    record_start = chunk.size();
    RecordHeader header{static_cast<uint16_t>(type), 0, 0};
    Append(&header, sizeof(header));
}

void Recorder::Append(const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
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
    const ChunkHeader header{static_cast<uint32_t>(compressed.size()),
                             static_cast<uint32_t>(chunk.size())};
    file.write(reinterpret_cast<const char*>(&header), sizeof(header));
    file.write(reinterpret_cast<const char*>(compressed.data()),
               static_cast<std::streamsize>(compressed.size()));
    file_bytes += sizeof(header) + compressed.size();
    chunk.clear();
}

void Recorder::DiffMemory() {
    if (finished) {
        return;
    }
    constexpr size_t page_bits = Tegra::MaxwellDeviceMemoryManager::PageBits();
    constexpr size_t page_size = size_t{1} << page_bits;
    const uint8_t* const base = smmu.PhysicalBase();
    const size_t page_count = static_cast<size_t>(smmu.PhysicalSize() >> page_bits);
    if (shadow.size() < page_count) {
        shadow.resize(page_count);
    }

    bool open = false;
    size_t payload = 0;
    alignas(64) uint8_t snapshot[page_size];
    for (size_t page = 0; page < page_count; ++page) {
        if (!smmu.IsPhysicalPageMapped(page)) {
            continue;
        }
        const uint8_t* const current = base + (page << page_bits);
        std::unique_ptr<uint8_t[]>& old = shadow[page];
        if (!old) {
            old = std::make_unique<uint8_t[]>(page_size); // Zeroed
        }
        if (std::memcmp(current, old.get(), page_size) == 0) {
            continue;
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
            const size_t start = i;
            size_t last = i;
            for (size_t j = i + 1; j < page_size; ++j) {
                if (snapshot[j] != previous[j]) {
                    last = j;
                } else if (j - last > RunMergeGap) {
                    break;
                }
            }
            const uint32_t length = static_cast<uint32_t>(last - start + 1);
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
            i = last + 1;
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
    if (finished) {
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
    active.store(nullptr, std::memory_order_release);
    LOG_INFO(Render, "GPU capture finished: {} frames, {} records, {} MiB file", frame_count,
             record_count, file_bytes >> 20);
}

} // namespace VideoCapture
