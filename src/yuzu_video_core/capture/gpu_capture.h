// SPDX-License-Identifier: GPL-2.0-or-later
// GPU capture recorder: journals the IVideo calls that change GPU-visible state and
// the guest memory the GPU can read. See docs/gpu-capture.md.

#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "yuzu_video_core/capture/gpu_capture_format.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"

namespace Tegra {
class GPU;
}

namespace VideoCapture {

class Recorder {
public:
    /// Starts a capture when NXEMU_GPU_CAPTURE names an output file.
    /// NXEMU_GPU_CAPTURE_FRAMES (default 600) stops it after that many composites.
    /// NXEMU_GPU_CAPTURE_START: "boot" (default) records from the start; "hotkey" waits for
    /// Ctrl+Shift+F12 or for the file <capture>.start; "frame:N" starts at composite N.
    /// A hot start saves the GPU state and all mapped memory, then records from there.
    static void StartFromEnvironment(Tegra::MaxwellDeviceMemoryManager& smmu, uint64_t program_id);
    /// Finishes the file of a running capture
    static void Shutdown();

    /// The running capture, or nullptr. Cheap: one relaxed load.
    static Recorder* Active() noexcept {
        return active.load(std::memory_order_acquire);
    }

    /// Serializes records. Held across the call execution where the order between
    /// threads matters (submissions); taken briefly otherwise.
    [[nodiscard]] std::unique_lock<std::mutex> Lock() {
        return std::unique_lock{mutex};
    }

    /// Writes one record made of the given trivially copyable fields. Requires Lock().
    template <typename... Fields>
    void Write(Rec type, const Fields&... fields) {
        if (finished) {
            return;
        }
        BeginRecord(type);
        (Append(&fields, sizeof(Fields)), ...);
        EndRecord();
    }
    /// Writes one record from raw parts. Requires Lock().
    void WriteParts(Rec type, std::initializer_list<std::pair<const void*, size_t>> parts);

    /// Journals the guest memory changed since the last call. Requires Lock().
    void DiffMemory();

    /// Records a device mapping with the physical pages it resolved to. Requires Lock().
    void WriteMemoryMap(uint64_t address, uint64_t virtual_address, uint64_t size, uint64_t asid,
                        bool track);

    /// Counts a presented frame; finishes the capture after the requested count. Requires Lock().
    void FrameDone();

    /// True once frames are recorded (always for a boot start)
    bool Recording() const noexcept {
        return !waiting && !finished;
    }
    bool Waiting() const noexcept {
        return waiting && !finished;
    }
    /// Hot start: checks the trigger at a composite. Requires Lock().
    bool PollTrigger();
    /// Hot start: saves the GPU state once the GPU ran all pushed work, then records frames.
    /// Requires Lock(), and no submission in flight from this thread.
    void StartHot(Tegra::GPU& gpu);

private:
    Recorder(Tegra::MaxwellDeviceMemoryManager& smmu, std::ofstream&& file, uint64_t max_frames);

    void BeginRecord(Rec type);
    void Append(const void* data, size_t size);
    void EndRecord();
    void FlushChunk();
    void Finish();

    static inline std::atomic<Recorder*> active{};
    static inline std::unique_ptr<Recorder> instance;

    std::mutex mutex;
    Tegra::MaxwellDeviceMemoryManager& smmu;
    std::ofstream file;
    std::vector<uint8_t> chunk;
    size_t record_start = 0;
    uint64_t record_count = 0;
    uint64_t frame_count = 0;
    uint64_t max_frames = 0;
    uint64_t diff_bytes = 0;
    uint64_t file_bytes = 0;
    bool finished = false;
    bool waiting = false;          // Hot start not triggered yet
    uint64_t start_frame = 0;      // frame:N trigger, 0 = hotkey
    uint64_t waited_frames = 0;
    std::string trigger_file;
    std::string output_path;
    // Last journaled content of each physical page, allocated on first mapping (zero, like
    // the replayer's backing)
    std::vector<std::unique_ptr<uint8_t[]>> shadow;
};

} // namespace VideoCapture
