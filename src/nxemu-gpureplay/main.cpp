// SPDX-License-Identifier: GPL-2.0-or-later
// nxgpureplay: replays a GPU capture (.nxgcap) through the video module, without the game.
// See docs/gpu-capture.md.

#include <windows.h>
// After windows.h
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <common/path.h>
#include <nxemu-core/app_init.h>
#include <nxemu-core/modules/module_notification.h>
#include <nxemu-core/modules/module_settings.h>
#include <nxemu-core/modules/video_module.h>
#include <nxemu-core/settings/core_settings.h>
#include <nxemu-core/settings/identifiers.h>
#include <nxemu-core/settings/settings.h>
#include <nxemu-video/gpu_sync_level.h>
#include <nxemu-video/video_settings_identifiers.h>
#include <yuzu_common/fs/path_util.h>
#include <yuzu_common/logging/log.h>
#include <yuzu_common/nvdata.h>
#include <zstd.h>
#include <yuzu_video_core/capture/gpu_capture_format.h>

#include "stub_modules.h"

namespace {

using namespace VideoCapture;

constexpr uint64_t PageBits = 12;
constexpr uint64_t PageSize = uint64_t{1} << PageBits;

// ---------------------------------------------------------------------------------------------
// Guest physical memory is committed once so the renderer can import entire ranges.

class ReplayDeviceMemory final : public IDeviceMemory {
public:
    explicit ReplayDeviceMemory(uint64_t size_) : size{size_} {
        // Committed at once, like the emulator's backing: Vulkan imports guest RAM in chunks
        // and an import over uncommitted pages fails. Untouched pages cost no physical memory.
        base = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    ~ReplayDeviceMemory() {
        if (base != nullptr) {
            VirtualFree(base, 0, MEM_RELEASE);
        }
    }
    bool Valid() const {
        return base != nullptr;
    }
    uint8_t* Base() {
        return base;
    }

    const uint8_t* BackingBasePointer() const override {
        return base;
    }
    uint64_t BackingSize() const override {
        return size;
    }
    uint8_t* VirtualBasePointer() override {
        return base;
    }
    void EnableDirectMappedAddress() override {}
    void MarkBackingPinned(uint64_t, uint64_t) const override {}
    void UnmarkBackingPinned(uint64_t, uint64_t) const override {}

private:
    uint8_t* base = nullptr;
    uint64_t size = 0;
};

// ---------------------------------------------------------------------------------------------
// A guest process as the SMMU sees it: virtual pages resolved to the physical pages recorded
// with each Host1xMemoryMap

class ReplayProcessMemory final : public StubMemory {
public:
    explicit ReplayProcessMemory(ReplayDeviceMemory& memory_) : memory{memory_} {}

    void SetPage(uint64_t vaddr_page, uint64_t physical) {
        pages[vaddr_page] = physical;
    }

    bool IsValidVirtualAddressRange(uint64_t, uint64_t) const override {
        return true;
    }
    uint8_t* GetPointerSilent(uint64_t vaddr) override {
        const std::unordered_map<uint64_t, uint64_t>::iterator it = pages.find(vaddr >> PageBits);
        if (it == pages.end() || it->second == 0) {
            return nullptr;
        }
        return memory.Base() + it->second + (vaddr & (PageSize - 1));
    }
    bool NceAccessAllowed(uint64_t, bool) override {
        return true;
    }
    bool ReadBlock(uint64_t src_addr, void* dest_buffer, uint64_t size) override {
        uint8_t* out = static_cast<uint8_t*>(dest_buffer);
        while (size > 0) {
            const uint64_t chunk = std::min(size, PageSize - (src_addr & (PageSize - 1)));
            const uint8_t* src = GetPointerSilent(src_addr);
            if (src == nullptr) {
                std::memset(out, 0, static_cast<size_t>(chunk));
            } else {
                std::memcpy(out, src, static_cast<size_t>(chunk));
            }
            out += chunk;
            src_addr += chunk;
            size -= chunk;
        }
        return true;
    }
    bool WriteBlock(uint64_t dest_addr, const void* src_buffer, uint64_t size) override {
        const uint8_t* in = static_cast<const uint8_t*>(src_buffer);
        while (size > 0) {
            const uint64_t chunk = std::min(size, PageSize - (dest_addr & (PageSize - 1)));
            if (uint8_t* dst = GetPointerSilent(dest_addr)) {
                std::memcpy(dst, in, static_cast<size_t>(chunk));
            }
            in += chunk;
            dest_addr += chunk;
            size -= chunk;
        }
        return true;
    }
    bool WriteGpuReadback(uint64_t, uint8_t*, const uint8_t*, uint64_t,
                          void (*)(uint8_t*, const uint8_t*, uint64_t, void*), void*) override {
        return false; // The caller writes the whole range itself
    }
    bool TryRunInPlaceGpuReadback(uint64_t, uint8_t* dst, uint64_t size,
                                  void (*fn)(uint8_t*, uint64_t, void*), void* user) override {
        fn(dst, size, user);
        return true;
    }

private:
    ReplayDeviceMemory& memory;
    std::unordered_map<uint64_t, uint64_t> pages;
};

// Index of the capture record being replayed. GPU timestamps derive from it, not from host time
// or from how many times something asked for the time: both change with host speed.
std::atomic<uint64_t> g_record_index{0};

class ReplayOperatingSystem final : public StubOperatingSystem {
public:
    explicit ReplayOperatingSystem(ReplayDeviceMemory& memory_) : memory{memory_} {}
    IDeviceMemory& DeviceMemory() override {
        return memory;
    }
    bool IsPoweredOn() const override {
        return true;
    }
    uint64_t GetGPUTicks() override {
        // One step per record, plus one per call within the record so the time still moves
        std::scoped_lock lock{ticks_mutex};
        const uint64_t record = g_record_index.load(std::memory_order_relaxed);
        if (record != ticks_record) {
            ticks_record = record;
            calls_in_record = 0;
        }
        return record * 1'000'000 + (++calls_in_record) * 16;
    }

private:
    ReplayDeviceMemory& memory;
    std::mutex ticks_mutex;
    uint64_t ticks_record = 0;
    uint64_t calls_in_record = 0;
};

class ReplaySystemModules final : public StubSystemModulesBase {
public:
    ReplaySystemModules(ReplayOperatingSystem& os_) : os{os_} {}
    bool IsValid() const override {
        return true;
    }
    ISystemloader& Systemloader() override {
        return loader;
    }
    IOperatingSystem& OperatingSystem() override {
        return os;
    }
    IVideo& Video() override {
        return *video;
    }

    IVideo* video = nullptr;

private:
    ReplayOperatingSystem& os;
    StubSystemLoader loader;
};

class ReplayWindow final : public IRenderWindow {
public:
    explicit ReplayWindow(HWND hwnd_) : hwnd{hwnd_} {}
    void* RenderSurface() const override {
        return hwnd;
    }
    void* DisplayConnection() const override {
        return nullptr;
    }
    RenderWindowSystem WindowSystem() const override {
        return RenderWindowSystem::Windows;
    }
    float PixelRatio() const override {
        return 1.0f;
    }
    void OnFramePresented(void*, uint32_t) override {}

private:
    HWND hwnd;
};

HWND CreateReplayWindow(int width, int height, bool visible) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"nxgpureplay";
    RegisterClassW(&wc);
    RECT rect{0, 0, width, height};
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"NXEmu GPU replay", WS_OVERLAPPEDWINDOW,
                              CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left,
                              rect.bottom - rect.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (hwnd != nullptr && visible) {
        ShowWindow(hwnd, SW_SHOW);
    }
    return hwnd;
}

void PumpMessages() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

// ---------------------------------------------------------------------------------------------
// Capture reading

class CaptureReader {
public:
    bool Open(const std::filesystem::path& path) {
        file.open(path, std::ios::binary);
        if (!file.read(reinterpret_cast<char*>(&header), sizeof(header))) {
            return false;
        }
        if (std::memcmp(header.magic, FileMagic, sizeof(FileMagic)) != 0 ||
            header.version != FormatVersion || header.header_size < sizeof(FileHeader) ||
            header.physical_size == 0 || header.physical_size % PageSize != 0) {
            return false;
        }
        file.seekg(header.header_size);
        return true;
    }
    const FileHeader& Header() const {
        return header;
    }
    /// Next record, or false at the end of the file
    bool Next(RecordHeader& record, const uint8_t*& payload) {
        if (offset == chunk.size() && !ReadChunk()) {
            return false;
        }
        if (chunk.size() - offset < sizeof(record)) {
            return false;
        }
        std::memcpy(&record, chunk.data() + offset, sizeof(record));
        offset += sizeof(record);
        if (record.size > chunk.size() - offset) {
            return false;
        }
        payload = chunk.data() + offset;
        offset += record.size;
        return true;
    }

private:
    bool ReadChunk() {
        ChunkHeader chunk_header;
        if (!file.read(reinterpret_cast<char*>(&chunk_header), sizeof(chunk_header))) {
            return false;
        }
        // The recorder normally flushes at 8 MiB. Allow a large final record.
        constexpr size_t max_chunk_size = 128u << 20;
        if (chunk_header.raw_size < sizeof(RecordHeader) || chunk_header.raw_size > max_chunk_size ||
            chunk_header.compressed_size == 0 ||
            chunk_header.compressed_size > ZSTD_compressBound(chunk_header.raw_size)) {
            return false;
        }
        compressed.resize(chunk_header.compressed_size);
        if (!file.read(reinterpret_cast<char*>(compressed.data()), compressed.size())) {
            return false;
        }
        chunk.resize(chunk_header.raw_size);
        offset = 0;
        return ZSTD_decompress(chunk.data(), chunk.size(), compressed.data(), compressed.size()) ==
               chunk.size();
    }

    std::ifstream file;
    FileHeader header{};
    std::vector<uint8_t> compressed;
    std::vector<uint8_t> chunk;
    size_t offset = 0;
};

class PayloadReader {
public:
    explicit PayloadReader(std::span<const uint8_t> payload) : data{payload} {}

    bool Empty() const { return data.empty(); }
    bool Failed() const { return failed; }

    template <typename T>
    T Get() {
        T value{};
        const uint8_t* src = Bytes(sizeof(T));
        if (src != nullptr) {
            std::memcpy(&value, src, sizeof(T));
        }
        return value;
    }

    template <typename T>
    std::vector<T> Array(uint32_t count) {
        if (count > data.size() / sizeof(T)) {
            failed = true;
            return {};
        }
        const size_t size = sizeof(T) * count;
        const uint8_t* src = Bytes(size);
        if (src == nullptr) {
            return {};
        }
        std::vector<T> values(count);
        if (size != 0) {
            std::memcpy(values.data(), src, size);
        }
        return values;
    }

    const uint8_t* Bytes(size_t size) {
        if (failed || size > data.size()) {
            failed = true;
            return nullptr;
        }
        const uint8_t* result = data.data();
        data = data.subspan(size);
        return result;
    }

private:
    std::span<const uint8_t> data;
    bool failed = false;
};

// FNV-1a 64: stable across builds, enough to tell frames apart
uint64_t HashBytes(const uint8_t* data, size_t size) {
    uint64_t hash = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; ++i) {
        hash = (hash ^ data[i]) * 0x100000001b3ull;
    }
    return hash;
}

bool WriteTga(const std::filesystem::path& path, const uint8_t* rgba, uint32_t width,
              uint32_t height) {
    std::ofstream out{path, std::ios::binary};
    uint8_t header[18]{};
    header[2] = 2; // Uncompressed true color
    header[12] = static_cast<uint8_t>(width);
    header[13] = static_cast<uint8_t>(width >> 8);
    header[14] = static_cast<uint8_t>(height);
    header[15] = static_cast<uint8_t>(height >> 8);
    header[16] = 32;
    header[17] = 0x28; // Top-left origin, 8 alpha bits
    out.write(reinterpret_cast<const char*>(header), sizeof(header));
    std::vector<uint8_t> bgra(static_cast<size_t>(width) * height * 4);
    for (size_t i = 0; i < bgra.size(); i += 4) {
        bgra[i + 0] = rgba[i + 2];
        bgra[i + 1] = rgba[i + 1];
        bgra[i + 2] = rgba[i + 0];
        bgra[i + 3] = 255;
    }
    out.write(reinterpret_cast<const char*>(bgra.data()), bgra.size());
    out.close();
    return out.good();
}

bool ReadTga(const std::filesystem::path& path, std::vector<uint8_t>& bgra, uint32_t& width,
             uint32_t& height) {
    std::ifstream in{path, std::ios::binary};
    uint8_t header[18]{};
    if (!in.read(reinterpret_cast<char*>(header), sizeof(header)) || header[2] != 2 ||
        header[16] != 32) {
        return false; // Only what WriteTga writes
    }
    in.seekg(header[0], std::ios::cur);
    width = header[12] | (header[13] << 8);
    height = header[14] | (header[15] << 8);
    const size_t bytes = static_cast<size_t>(width) * height * 4;
    if (bytes == 0 || bytes > std::filesystem::file_size(path)) {
        return false;
    }
    bgra.resize(bytes);
    return static_cast<bool>(in.read(reinterpret_cast<char*>(bgra.data()), bgra.size()));
}

struct CompareOptions {
    std::filesystem::path a;
    std::filesystem::path b;
    std::filesystem::path report; // Diff images of failing frames, empty = <b>/compare
    uint32_t pixel_tolerance = 8;  // Channel difference that counts a pixel as changed
    uint64_t max_pixels = 64;      // Changed pixels a frame may have
};

std::map<uint64_t, uint64_t> ReadHashes(const std::filesystem::path& dir) {
    std::map<uint64_t, uint64_t> hashes;
    std::ifstream in{dir / "hashes.txt"};
    std::string line;
    while (std::getline(in, line)) {
        unsigned long long frame = 0, hash = 0;
        char extra;
        if (std::sscanf(line.c_str(), "%llu %llx %c", &frame, &hash, &extra) != 2 ||
            !hashes.emplace(frame, hash).second) {
            return {};
        }
    }
    return hashes;
}

/// Compares two replays of the same capture. Frames with equal hashes pass; others pass while
/// at most max_pixels pixels differ by more than pixel_tolerance on a channel (GPU noise from
/// atomics and blending order). Returns 0 = same, 3 = frames over the tolerance, 4 = the
/// replays cannot be compared.
int CompareReplays(const CompareOptions& options) {
    const std::map<uint64_t, uint64_t> hashes_a = ReadHashes(options.a);
    const std::map<uint64_t, uint64_t> hashes_b = ReadHashes(options.b);
    if (hashes_a.empty() || hashes_a.size() != hashes_b.size()) {
        std::printf("compare: frame count differs (%zu vs %zu)\n", hashes_a.size(),
                    hashes_b.size());
        return 4;
    }
    const std::filesystem::path report =
        options.report.empty() ? options.b / "compare" : options.report;
    uint64_t exact = 0;
    uint64_t noise = 0;
    uint64_t failed = 0;
    uint64_t missing = 0;
    std::vector<uint8_t> image_a;
    std::vector<uint8_t> image_b;
    for (const auto& [frame, hash] : hashes_a) {
        const std::map<uint64_t, uint64_t>::const_iterator other = hashes_b.find(frame);
        if (other == hashes_b.end()) {
            ++missing;
            continue;
        }
        if (other->second == hash) {
            ++exact;
            continue;
        }
        char name[32];
        std::snprintf(name, sizeof(name), "frame_%05llu.tga", static_cast<unsigned long long>(frame));
        uint32_t wa = 0, ha = 0, wb = 0, hb = 0;
        if (!ReadTga(options.a / name, image_a, wa, ha) || !ReadTga(options.b / name, image_b, wb, hb) ||
            wa != wb || ha != hb) {
            std::printf("  frame %05llu: hashes differ, no comparable images\n",
                        static_cast<unsigned long long>(frame));
            ++missing;
            continue;
        }
        uint64_t changed = 0;
        uint64_t any = 0;
        uint32_t worst = 0;
        std::vector<uint8_t> diff(image_a.size());
        for (size_t i = 0; i < image_a.size(); i += 4) {
            uint32_t pixel = 0;
            for (size_t c = 0; c < 3; ++c) {
                const uint32_t d = static_cast<uint32_t>(std::abs(int{image_a[i + c]} - int{image_b[i + c]}));
                pixel = std::max(pixel, d);
                diff[i + c] = static_cast<uint8_t>(std::min<uint32_t>(255, d * 8));
            }
            diff[i + 3] = 255;
            any += pixel != 0;
            changed += pixel > options.pixel_tolerance;
            worst = std::max(worst, pixel);
        }
        if (changed <= options.max_pixels) {
            ++noise;
            continue;
        }
        ++failed;
        std::printf("  frame %05llu: %llu pixels over tolerance (%llu differ, max %u)\n",
                    static_cast<unsigned long long>(frame), static_cast<unsigned long long>(changed),
                    static_cast<unsigned long long>(any), worst);
        std::filesystem::create_directories(report);
        // Diff x8, then both frames, for a quick look
        std::vector<uint8_t> rgba(diff.size());
        const auto to_rgba = [&](const std::vector<uint8_t>& bgra, const char* prefix) {
            for (size_t i = 0; i < bgra.size(); i += 4) {
                rgba[i + 0] = bgra[i + 2];
                rgba[i + 1] = bgra[i + 1];
                rgba[i + 2] = bgra[i + 0];
                rgba[i + 3] = 255;
            }
            WriteTga(report / (std::string{prefix} + name), rgba.data(), wa, ha);
        };
        to_rgba(diff, "diff_");
        to_rgba(image_a, "a_");
        to_rgba(image_b, "b_");
    }
    std::printf("compare: %zu frames, %llu exact, %llu within tolerance, %llu over, %llu missing "
                "(tolerance %u levels, %llu pixels)\n",
                hashes_a.size(), static_cast<unsigned long long>(exact),
                static_cast<unsigned long long>(noise), static_cast<unsigned long long>(failed),
                static_cast<unsigned long long>(missing), options.pixel_tolerance,
                static_cast<unsigned long long>(options.max_pixels));
    if (missing != 0) {
        return 4;
    }
    return failed != 0 ? 3 : 0;
}

bool ParseCompare(int argc, char** argv, CompareOptions& options) {
    if (argc < 4) {
        return false;
    }
    options.a = std::filesystem::u8path(argv[2]);
    options.b = std::filesystem::u8path(argv[3]);
    for (int i = 4; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--report" && i + 1 < argc) {
            options.report = std::filesystem::u8path(argv[++i]);
        } else if (arg == "--pixel-tolerance" && i + 1 < argc) {
            options.pixel_tolerance = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0));
        } else if (arg == "--max-pixels" && i + 1 < argc) {
            options.max_pixels = std::strtoull(argv[++i], nullptr, 0);
        } else {
            return false;
        }
    }
    return true;
}

/// CPU cycles of the threads of this process so far, by thread name
std::map<std::string, uint64_t> ThreadCycles() {
    std::map<std::string, uint64_t> cycles;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != GetCurrentProcessId()) {
            continue;
        }
        const HANDLE thread =
            OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
        if (thread == nullptr) {
            continue;
        }
        ULONG64 count = 0;
        PWSTR name = nullptr;
        if (QueryThreadCycleTime(thread, &count) &&
            SUCCEEDED(GetThreadDescription(thread, &name))) {
            cycles[std::filesystem::path{name}.string()] += count;
        }
        LocalFree(name);
        CloseHandle(thread);
    }
    CloseHandle(snapshot);
    return cycles;
}

struct Options {
    std::filesystem::path capture;
    std::filesystem::path out;
    uint64_t max_frames = ~uint64_t{0};
    bool images = true;
    bool async_gpu = false;
    bool visible = true;
    bool trace = false;
    uint64_t cycles_from = 0; // Frames to leave out of the thread cycles, 0 = do not report
    bool gpu_time = false;    // Report the host GPU time of the same frames
    GpuSyncLevel level = GpuSyncLevel::Exact;
    std::filesystem::path video; // Video module to load, empty = modules/video of this exe
};

void PrintUsage() {
    std::fprintf(stderr,
                 "usage: nxgpureplay <capture.nxgcap> [--out dir] [--frames N] [--no-images]\n"
                 "                   [--async-gpu] [--hidden] [--cycles-from frame]\n"
                 "                   [--gpu-time] [--video nxemu-video.dll] [--level exact|fast|relaxed]\n"
                 "Writes <out>/hashes.txt (one line per frame) and <out>/frame_NNNNN.tga.\n"
                 "       nxgpureplay --compare <replay dir A> <replay dir B> [--report dir]\n"
                 "                   [--pixel-tolerance 8] [--max-pixels 64]\n"
                 "Exit code 0 = same within tolerance, 3 = frames over tolerance, 4 = not comparable.\n");
}

bool ParseOptions(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--out" && i + 1 < argc) {
            options.out = std::filesystem::u8path(argv[++i]);
        } else if (arg == "--frames" && i + 1 < argc) {
            options.max_frames = std::strtoull(argv[++i], nullptr, 0);
        } else if (arg == "--no-images") {
            options.images = false;
        } else if (arg == "--async-gpu") {
            options.async_gpu = true;
        } else if (arg == "--cycles-from" && i + 1 < argc) {
            options.cycles_from = std::strtoull(argv[++i], nullptr, 0);
        } else if (arg == "--gpu-time") {
            options.gpu_time = true;
        } else if (arg == "--trace") {
            options.trace = true;
        } else if (arg == "--video" && i + 1 < argc) {
            options.video = std::filesystem::u8path(argv[++i]);
        } else if (arg == "--level" && i + 1 < argc) {
            const std::string level = argv[++i];
            if (level == "exact") {
                options.level = GpuSyncLevel::Exact;
            } else if (level == "fast") {
                options.level = GpuSyncLevel::Fast;
            } else if (level == "relaxed") {
                options.level = GpuSyncLevel::Relaxed;
            } else {
                return false;
            }
        } else if (arg == "--hidden") {
            options.visible = false;
        } else if (!arg.empty() && arg[0] != '-' && options.capture.empty()) {
            options.capture = std::filesystem::u8path(arg);
        } else {
            return false;
        }
    }
    if (options.capture.empty()) {
        return false;
    }
    if (options.out.empty()) {
        options.out = options.capture;
        options.out.replace_extension(".replay");
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string{argv[1]} == "--compare") {
        CompareOptions compare;
        if (!ParseCompare(argc, argv, compare)) {
            PrintUsage();
            return 2;
        }
        return CompareReplays(compare);
    }
    Options options;
    if (!ParseOptions(argc, argv, options)) {
        PrintUsage();
        return 2;
    }
    CaptureReader reader;
    if (!reader.Open(options.capture)) {
        std::fprintf(stderr, "nxgpureplay: %s is not a capture of this format version\n",
                     Common::FS::PathToUTF8String(options.capture).c_str());
        return 1;
    }
    const FileHeader& header = reader.Header();
    if (header.page_bits != PageBits) {
        std::fprintf(stderr, "nxgpureplay: unsupported page size\n");
        return 1;
    }
    std::filesystem::create_directories(options.out);

    // Use an isolated config directory so user settings (resolution scale, accuracy flags, etc.)
    // never leak into replays or get overwritten by SetupVideoSetting.
    const std::filesystem::path configDir = options.out / "config";
    std::filesystem::create_directories(configDir);
    const std::string appDir = Common::FS::PathToUTF8String(configDir);
    const std::string logFile = Common::FS::PathToUTF8String(options.out / "nxgpureplay_log.txt");
    if (!AppInit(Path(Path::MODULE_DIRECTORY), appDir.c_str(), nullptr, logFile.c_str(), nullptr)) {
        std::fprintf(stderr, "nxgpureplay: application settings failed to initialize\n");
        return 1;
    }
    const std::filesystem::path modules = Common::FS::GetExeDirectory() / "modules";
    if (std::filesystem::is_directory(modules)) {
        coreSettings.moduleDir = Path(Common::FS::PathToUTF8String(modules).c_str(), "");
    }

    ReplayDeviceMemory memory{header.physical_size};
    if (!memory.Valid()) {
        std::fprintf(stderr, "nxgpureplay: cannot reserve %llu MiB of guest memory\n",
                     static_cast<unsigned long long>(header.physical_size >> 20));
        AppCleanup();
        return 1;
    }
    ReplayOperatingSystem os{memory};
    ReplaySystemModules system{os};
    HWND hwnd = CreateReplayWindow(1280, 720, options.visible);
    ReplayWindow window{hwnd};

    // Never capture the replay itself if NXEMU_GPU_CAPTURE is set in the environment
    _putenv_s("NXEMU_GPU_CAPTURE", "");
    ModuleNotification notification;
    ModuleSettings moduleSettings;
    VideoModule videoModule;
    const Path videoPath = options.video.empty()
                               ? Path((const char*)coreSettings.moduleDir, coreSettings.moduleVideo.c_str())
                               : Path(Common::FS::PathToUTF8String(std::filesystem::absolute(options.video)).c_str());
    if (!videoModule.Load(videoPath, &notification, &moduleSettings)) {
        std::fprintf(stderr, "nxgpureplay: cannot load %s\n", (const char*)videoPath);
        AppCleanup();
        return 1;
    }
    IVideo* video = videoModule.CreateVideo(window, system);
    system.video = video;
    if (video == nullptr || !video->Initialize()) {
        std::fprintf(stderr, "nxgpureplay: the video module failed to start\n");
        AppCleanup();
        return 1;
    }
    // Deterministic replay: shaders built before the draw, no disk cache, GPU in step with the
    // replay thread unless asked otherwise. Set after Initialize: it loads the video settings
    // saved by the user and would replace these, and before EmulationStarting, which creates the
    // GPU that reads them.
    // Some of them are debug settings, locked to their default until those are enabled.
    SettingsStore& settings = SettingsStore::GetInstance();
    settings.SetDebugSettingsEnabled(true);
    settings.SetBool(NXVideoSetting::SystemUseAsynchronousGPUEmulation, options.async_gpu);
    settings.SetBool(NXVideoSetting::GameUseAsynchronousGPUEmulation, options.async_gpu);
    for (const char* setting : {NXVideoSetting::SystemUseAsynchronousShaderBuilding,
                                NXVideoSetting::GameUseAsynchronousShaderBuilding,
                                NXVideoSetting::SystemUseDiskPipelineCache,
                                NXVideoSetting::GameUseDiskPipelineCache,
                                NXVideoSetting::SystemUseVulkanPipelineCache,
                                NXVideoSetting::GameUseVulkanPipelineCache,
                                NXVideoSetting::RecordShaderRecipes}) {
        settings.SetBool(setting, false);
    }
    // Exact is what captures are compared on. Fast replays the same images: guest stores wait as
    // a faulting store does. Relaxed uses whatever is ready, so its images may differ.
    for (const GpuSyncSetting& setting : GpuSyncSettings) {
        const bool value = GpuSyncValue(setting, options.level);
        if (setting.system != nullptr) {
            settings.SetBool(setting.system, value);
        }
        settings.SetBool(setting.active, value);
    }
    // NXEMU_REPLAY_FALSE / NXEMU_REPLAY_TRUE: comma separated setting names (SplitGpuThread for
    // nxvideo:SystemSplitGpuThread and nxvideo:GameSplitGpuThread) to force, for experiments
    for (const auto& [env, value] : {std::pair{"NXEMU_REPLAY_FALSE", false},
                                     std::pair{"NXEMU_REPLAY_TRUE", true}}) {
        const char* list = std::getenv(env);
        std::string names = list != nullptr ? list : "";
        size_t pos = 0;
        while (pos < names.size()) {
            const size_t end = std::min(names.find(',', pos), names.size());
            const std::string name = names.substr(pos, end - pos);
            pos = end + 1;
            if (name.empty()) {
                continue;
            }
            if (name.find(':') != std::string::npos) {
                // A full identifier, such as nxcore:GpuExactReadback
                settings.SetBool(name.c_str(), value);
            } else {
                for (const char* scope : {"nxvideo:System", "nxvideo:Game"}) {
                    settings.SetBool((std::string(scope) + name).c_str(), value);
                }
            }
            std::printf("nxgpureplay: %s = %s\n", name.c_str(), value ? "on" : "off");
        }
    }
    videoModule.EmulationStarting();
    // The GPU starts on another thread and cannot be told of a memory write before that: wait for
    // it, as the emulation thread does before it runs a game
    const auto gpu_state = [&settings] {
        return static_cast<GpuInitializationState>(
            settings.GetInt(NXCoreSetting::GpuInitializationState));
    };
    while (gpu_state() == GpuInitializationState::Preparing) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    if (gpu_state() != GpuInitializationState::Ready) {
        std::fprintf(stderr, "nxgpureplay: the GPU failed to start\n");
        AppCleanup();
        return 1;
    }

    // Hot-start captures carry the GPU state at their start, loaded by the video module
    using LoadStateFn = bool(__cdecl*)(uint16_t, const uint8_t*, uint32_t);
    const HMODULE module = GetModuleHandleW(std::filesystem::u8path((const char*)videoPath).c_str());
    const LoadStateFn load_state =
        reinterpret_cast<LoadStateFn>(GetProcAddress(module, "GpuCaptureLoadState"));
    using WaitFn = void(__cdecl*)();
    const WaitFn wait_for_submissions =
        reinterpret_cast<WaitFn>(GetProcAddress(module, "GpuCaptureWaitForSubmissions"));
    using CompositeAwaitsFencesFn = bool(__cdecl*)();
    const CompositeAwaitsFencesFn composite_awaits_fences =
        reinterpret_cast<CompositeAwaitsFencesFn>(
            GetProcAddress(module, "GpuCaptureCompositeAwaitsFences"));

    std::unordered_map<uint64_t, std::unique_ptr<ReplayProcessMemory>> processes;
    std::unordered_map<int32_t, IChannelState*> channels;
    std::ofstream hashes{options.out / "hashes.txt"};
    std::vector<uint8_t> image;

    RecordHeader record{};
    const uint8_t* payload = nullptr;
    uint64_t frames = 0;
    uint64_t submits = 0;
    uint64_t record_index = 0;
    bool complete = false;
    bool pending_submissions = false;
    bool pending_composite = false;
    std::optional<uint64_t> pending_frame_index;
    const char* error_message = nullptr;
    std::map<std::string, uint64_t> first_cycles;
    uint64_t first_gpu_time = 0;
    video->MeasureGpuTime(options.gpu_time);
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();

    const auto fail = [&](const char* message) -> bool {
        error_message = message;
        return false;
    };
    const auto emit_frame = [&](uint64_t index) -> bool {
        uint32_t width = 0, height = 0;
        const uint32_t size = video->GetLinearAppletCaptureBuffer(nullptr, 0, &width, &height);
        image.resize(size);
        if (size == 0 ||
            video->GetLinearAppletCaptureBuffer(image.data(), size, &width, &height) != size ||
            uint64_t{width} * height * 4 != size) {
            return fail("invalid frame buffer");
        }
        const uint64_t hash = HashBytes(image.data(), image.size());
        char line[64];
        std::snprintf(line, sizeof(line), "%05llu %016llx\n",
                      static_cast<unsigned long long>(index),
                      static_cast<unsigned long long>(hash));
        hashes << line;
        if (options.images) {
            char name[32];
            std::snprintf(name, sizeof(name), "frame_%05llu.tga",
                          static_cast<unsigned long long>(index));
            if (!WriteTga(options.out / name, image.data(), width, height)) {
                return fail("cannot write frame image");
            }
        }
        ++frames;
        if (options.cycles_from != 0 && frames == options.cycles_from) {
            first_cycles = ThreadCycles();
            first_gpu_time = video->GpuTimeNs();
            // A profiler can wait for this one
            if (const HANDLE event =
                    OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\nxgpureplay-cycles")) {
                SetEvent(event);
                CloseHandle(event);
            }
        }
        PumpMessages();
        return true;
    };
    const auto emit_pending_frame = [&]() -> bool {
        pending_composite = false;
        if (!pending_frame_index.has_value()) {
            return true;
        }
        const uint64_t index = *pending_frame_index;
        pending_frame_index.reset();
        return emit_frame(index);
    };
    // Completes the pending composite if its fences fired, and leaves it pending otherwise.
    const auto try_complete_composite = [&]() -> bool {
        if (wait_for_submissions != nullptr) {
            wait_for_submissions();
            pending_submissions = false;
        }
        // Older modules cannot tell: wait for the composite itself
        if (composite_awaits_fences != nullptr && composite_awaits_fences()) {
            return true;
        }
        video->WaitForComposite();
        return emit_pending_frame();
    };
    // Nothing left to replay can signal the pending composite. The host GPU may still be on its
    // way to the fence, so give it time, then fail: waiting for the composite would never return.
    const auto finish_composite = [&]() -> bool {
        const std::chrono::steady_clock::time_point deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (true) {
            if (!try_complete_composite()) {
                return false;
            }
            if (!pending_composite) {
                return true;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return fail("the acquire fences of a composite never fired");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    };

    // A hot capture starts with an image of RAM encoded against zero, not
    // individual guest stores. Stop batching permanently at the first consumer.
    bool loading_snapshot = (header.flags & FlagHotStart) != 0;
    const auto replay_record = [&]() -> bool {
        PayloadReader in{{payload, record.size}};
        ++record_index;
        g_record_index.store(record_index, std::memory_order_relaxed);
        if (options.trace) {
            LOG_INFO(Frontend, "replay record {} type {} size {}", record_index, record.type, record.size);
        }
        const Rec type = static_cast<Rec>(record.type);
        if (type == Rec::Submit || type == Rec::Composite || type == Rec::Frame) {
            loading_snapshot = false;
        }
        // A later MemDiff can reuse the same pushbuffer, and remapping can replace
        // its backing. Keep consecutive submissions queued until the next boundary.
        if (pending_submissions && type != Rec::Submit && type != Rec::SyncpointIncrement) {
            wait_for_submissions();
            pending_submissions = false;
        }
        switch (type) {
        case Rec::AllocAs: {
            const uint32_t id = in.Get<uint32_t>();
            const uint64_t bits = in.Get<uint64_t>(), split = in.Get<uint64_t>();
            const uint64_t big = in.Get<uint64_t>(), page = in.Get<uint64_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            const uint32_t replayed = video->AllocAsEx(bits, split, big, page);
            if (replayed != id) {
                return fail("address space id diverged");
            }
            break;
        }
        case Rec::MapBuffer: {
            const uint32_t gmmu = in.Get<uint32_t>();
            const uint64_t gpu = in.Get<uint64_t>(), dev = in.Get<uint64_t>();
            const uint64_t size = in.Get<uint64_t>();
            const uint16_t kind = in.Get<uint16_t>();
            const bool big = in.Get<uint8_t>() != 0;
            if (in.Failed()) {
                return fail("truncated record");
            }
            video->MapBufferEx(gmmu, gpu, dev, size, kind, big);
            break;
        }
        case Rec::MapSparse: {
            const uint32_t gmmu = in.Get<uint32_t>();
            const uint64_t gpu = in.Get<uint64_t>(), size = in.Get<uint64_t>();
            const bool big = in.Get<uint8_t>() != 0;
            if (in.Failed()) {
                return fail("truncated record");
            }
            video->MapSparse(gmmu, gpu, size, big);
            break;
        }
        case Rec::Unmap: {
            const uint32_t gmmu = in.Get<uint32_t>();
            const uint64_t gpu = in.Get<uint64_t>(), size = in.Get<uint64_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            video->Unmap(gmmu, gpu, size);
            break;
        }
        case Rec::Host1xMemoryAllocate: {
            const uint64_t result = in.Get<uint64_t>(), size = in.Get<uint64_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            const uint64_t replayed = video->Host1xMemoryAllocate(size);
            if (replayed != result) {
                return fail("device allocation diverged");
            }
            break;
        }
        case Rec::Host1xAllocatorAllocate: {
            const uint32_t expected = in.Get<uint32_t>();
            const uint32_t size = in.Get<uint32_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            if (video->Host1xAllocatorAllocate(size) != expected) {
                return fail("Host1x allocator diverged");
            }
            break;
        }
        case Rec::Host1xAllocatorFree: {
            const uint32_t address = in.Get<uint32_t>(), size = in.Get<uint32_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            video->Host1xAllocatorFree(address, size);
            break;
        }
        case Rec::Host1xGMMUMap: {
            const uint64_t address = in.Get<uint64_t>(), vaddr = in.Get<uint64_t>();
            const uint64_t size = in.Get<uint64_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            video->Host1xGMMUMap(address, vaddr, size);
            break;
        }
        case Rec::Host1xGMMUUnmap: {
            const uint64_t address = in.Get<uint64_t>();
            const uint64_t size = in.Get<uint64_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            video->Host1xGMMUUnmap(address, size);
            break;
        }
        case Rec::Host1xMemoryMap: {
            const uint64_t address = in.Get<uint64_t>(), vaddr = in.Get<uint64_t>();
            const uint64_t size = in.Get<uint64_t>(), asid = in.Get<uint64_t>();
            const bool track = in.Get<uint8_t>() != 0;
            const uint32_t run_count = in.Get<uint32_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            std::unique_ptr<ReplayProcessMemory>& process = processes[asid];
            if (!process) {
                process = std::make_unique<ReplayProcessMemory>(memory);
            }
            const uint64_t page_count = size / PageSize + (size % PageSize != 0);
            uint64_t next_page = 0;
            for (uint32_t i = 0; i < run_count; ++i) {
                const uint64_t first = in.Get<uint64_t>(), physical = in.Get<uint64_t>();
                const uint64_t pages = in.Get<uint64_t>();
                if (in.Failed()) {
                    return fail("truncated record");
                }
                if (first != next_page || pages == 0 || pages > page_count - first ||
                    physical % PageSize != 0 || physical > memory.BackingSize() ||
                    pages > (memory.BackingSize() - physical) / PageSize) {
                    return fail("invalid physical page run");
                }
                next_page += pages;
                for (uint64_t page = 0; page < pages; ++page) {
                    process->SetPage((vaddr >> PageBits) + first + page,
                                     physical == 0 ? 0 : physical + (page << PageBits));
                }
            }
            if (next_page != page_count) {
                return fail("incomplete page map");
            }
            video->Host1xMemoryMap(address, vaddr, size, asid, track);
            break;
        }
        case Rec::Host1xMemoryUnmap: {
            const uint64_t address = in.Get<uint64_t>();
            const uint64_t size = in.Get<uint64_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            video->Host1xMemoryUnmap(address, size);
            break;
        }
        case Rec::Host1xFree: {
            const uint64_t start_address = in.Get<uint64_t>();
            const uint64_t size = in.Get<uint64_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            video->Host1xFree(start_address, size);
            break;
        }
        case Rec::Host1xTrackContinuity: {
            const uint64_t address = in.Get<uint64_t>(), vaddr = in.Get<uint64_t>();
            const uint64_t size = in.Get<uint64_t>(), asid = in.Get<uint64_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            video->Host1xMemoryTrackContinuity(address, vaddr, size, asid);
            break;
        }
        case Rec::RegisterProcess: {
            const uint64_t asid = in.Get<uint64_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            std::unique_ptr<ReplayProcessMemory>& process = processes[asid];
            if (!process) {
                process = std::make_unique<ReplayProcessMemory>(memory);
            }
            const uint64_t replayed = video->Host1xRegisterProcess(process.get());
            if (replayed != asid) {
                return fail("process diverged");
            }
            break;
        }
        case Rec::UnregisterProcess: {
            const uint64_t asid = in.Get<uint64_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            video->Host1xUnregisterProcess(asid);
            break;
        }
        case Rec::AllocateChannel: {
            const int32_t bind_id = in.Get<int32_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            if (channels.contains(bind_id)) {
                return fail("duplicate channel id");
            }
            IChannelState* channel = video->AllocateChannel();
            channels.emplace(bind_id, channel);
            if (!channel || channel->BindId() != bind_id) {
                return fail("channel id diverged");
            }
            break;
        }
        case Rec::ChannelInit: {
            const int32_t bind_id = in.Get<int32_t>();
            const uint64_t program_id = in.Get<uint64_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            const std::unordered_map<int32_t, IChannelState*>::iterator it = channels.find(bind_id);
            if (it == channels.end() || it->second == nullptr) {
                return fail("unknown channel in ChannelInit");
            }
            it->second->Init(program_id);
            break;
        }
        case Rec::ChannelSetMemoryManager: {
            const int32_t bind_id = in.Get<int32_t>();
            const uint32_t gmmu = in.Get<uint32_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            const std::unordered_map<int32_t, IChannelState*>::iterator it = channels.find(bind_id);
            if (it == channels.end() || it->second == nullptr) {
                return fail("unknown channel in ChannelSetMemoryManager");
            }
            it->second->SetMemoryManager(gmmu);
            break;
        }
        case Rec::SyncpointIncrement: {
            const uint32_t id = in.Get<uint32_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            if (id >= Service::Nvidia::MaxSyncPoints) {
                return fail("invalid syncpoint id");
            }
            video->HostSyncpointIncrement(id);
            if (pending_composite && !try_complete_composite()) {
                return false;
            }
            break;
        }
        case Rec::FramebufferLayout: {
            const uint32_t width = in.Get<uint32_t>();
            const uint32_t height = in.Get<uint32_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            video->UpdateFramebufferLayout(width, height);
            break;
        }
        case Rec::MemDiff: {
            uint8_t* const base = memory.Base();
            uint8_t* snapshot_page = nullptr;
            const auto publish_page = [&]() {
                if (snapshot_page != nullptr) {
                    video->InvalidateMemory(snapshot_page, PageSize);
                    snapshot_page = nullptr;
                }
            };
            while (!in.Empty()) {
                const uint64_t address = in.Get<uint64_t>();
                const uint32_t size = in.Get<uint32_t>();
                const uint8_t* bytes = in.Bytes(size);
                if (in.Failed() || bytes == nullptr) {
                    return fail("truncated record");
                }
                if (address >= memory.BackingSize() || size > memory.BackingSize() - address) {
                    return fail("memory diff outside backing");
                }
                // DiffMemory emits page-local nonzero runs. Establish ownership once
                // for the whole initial page, including its implicit zero bytes. Keep
                // exact run boundaries for every subsequent guest store.
                const uint64_t page_offset = address & (PageSize - 1);
                if (loading_snapshot && size != 0 && size <= PageSize - page_offset) {
                    uint8_t* const page = base + (address - page_offset);
                    if (snapshot_page != page) {
                        publish_page();
                        uint64_t last_page = ~uint64_t{0};
                        video->HandleRasterizerWrite(page, PageSize, &last_page,
                                                     [](uint64_t, uint64_t, void*) {}, nullptr);
                        snapshot_page = page;
                    }
                    std::memcpy(base + address, bytes, size);
                    continue;
                }
                publish_page();
                // A guest store faults on pages the GPU reads in place or downloads to, and
                // lands only after the handler waited for them: same order here
                uint64_t last_page = ~uint64_t{0};
                video->HandleRasterizerWrite(base + address, size, &last_page,
                                             [](uint64_t, uint64_t, void*) {}, nullptr);
                std::memcpy(base + address, bytes, size);
                // Same path as a CPU write the caches learn about
                video->InvalidateMemory(base + address, size);
            }
            publish_page();
            break;
        }
        case Rec::Submit: {
            const int32_t bind_id = in.Get<int32_t>();
            const uint32_t entry_count = in.Get<uint32_t>();
            const uint32_t prefetch_count = in.Get<uint32_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            if (!channels.contains(bind_id)) {
                return fail("submission on unknown channel");
            }
            const std::vector<uint64_t> entry_copy = in.Array<uint64_t>(entry_count);
            const std::vector<uint32_t> prefetch_copy = in.Array<uint32_t>(prefetch_count);
            if (in.Failed()) {
                return fail("truncated record");
            }
            video->PushGPUEntries(bind_id, entry_copy.data(), entry_count, prefetch_copy.data(),
                                  prefetch_count);
            pending_submissions = options.async_gpu;
            ++submits;
            if (pending_composite && !try_complete_composite()) {
                return false;
            }
            break;
        }
        case Rec::Composite: {
            const uint32_t layer_count = in.Get<uint32_t>();
            const uint32_t fence_count = in.Get<uint32_t>();
            std::vector<VideoFramebufferConfig> layers =
                in.Array<VideoFramebufferConfig>(layer_count);
            std::vector<VideoNvFence> fences = in.Array<VideoNvFence>(fence_count);
            if (in.Failed()) {
                return fail("truncated record");
            }
            // Live, a composite is only requested once the previous one completed
            if (pending_composite && !finish_composite()) {
                return false;
            }
            video->RequestComposite(layers.data(), layer_count, fences.data(), fence_count);
            pending_composite = true;
            // Only wait immediately if the acquire fences already fired; otherwise keep
            // dispatching subsequent records that signal the fence.
            if (!try_complete_composite()) {
                return false;
            }
            break;
        }
        case Rec::CancelComposite:
            if (pending_composite) {
                video->CancelPendingComposite();
                // The screen keeps its image
                if (!emit_pending_frame()) {
                    return false;
                }
            }
            break;
        case Rec::Frame: {
            const uint64_t index = in.Get<uint64_t>();
            in.Get<uint64_t>(); // Host timestamp
            if (in.Failed()) {
                return fail("truncated record");
            }
            const uint64_t expected_index = frames + (pending_frame_index.has_value() ? 1 : 0);
            if (index != expected_index) {
                return fail("unexpected frame index");
            }
            if (pending_composite) {
                if (!try_complete_composite()) {
                    return false;
                }
                if (pending_composite) {
                    if (pending_frame_index.has_value()) {
                        return fail("multiple frames queued on one pending composite");
                    }
                    pending_frame_index = index;
                    break;
                }
            }
            if (!emit_frame(index)) {
                return false;
            }
            break;
        }
        case Rec::SyncpointState:
        case Rec::ChannelState:
            if (load_state == nullptr || !load_state(record.type, payload, record.size)) {
                return fail("cannot load the start state");
            }
            break;
        case Rec::End: {
            const uint64_t expected_count = in.Get<uint64_t>();
            if (in.Failed()) {
                return fail("truncated record");
            }
            if (expected_count != record_index) {
                return fail("incorrect record count");
            }
            if (pending_composite && !finish_composite()) {
                return false;
            }
            complete = true;
            break;
        }
        default:
            return fail("unknown record type");
        }
        return true;
    };
    bool success = false;
    if (options.async_gpu && !wait_for_submissions) {
        error_message = "async replay requires GpuCaptureWaitForSubmissions";
    } else {
        bool ok = true;
        while (ok && !complete && frames < options.max_frames && reader.Next(record, payload)) {
            ok = replay_record();
        }
        if (pending_composite) {
            video->CancelPendingComposite();
        }
        hashes.close();
        if (ok) {
            success = hashes && frames != 0 && (complete || frames == options.max_frames);
            if (!success) {
                std::fprintf(stderr, "nxgpureplay: incomplete capture or missing frame output\n");
            }
        }
    }
    if (error_message != nullptr) {
        std::fprintf(stderr, "nxgpureplay: record %llu (type %u): %s\n",
                     static_cast<unsigned long long>(record_index), record.type, error_message);
    }
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (!first_cycles.empty() && frames > options.cycles_from) {
        for (const auto& [name, count] : ThreadCycles()) {
            std::printf("cycles %s: %.0f a frame\n", name.empty() ? "(no name)" : name.c_str(),
                        static_cast<double>(count - first_cycles[name]) /
                            static_cast<double>(frames - options.cycles_from));
        }
        if (options.gpu_time) {
            std::printf("host gpu: %.1f us a frame\n",
                        static_cast<double>(video->GpuTimeNs() - first_gpu_time) / 1000.0 /
                            static_cast<double>(frames - options.cycles_from));
        }
    }
    std::printf("nxgpureplay: %llu frames, %llu submits in %.2f s (%.1f fps)%s\n",
                static_cast<unsigned long long>(frames), static_cast<unsigned long long>(submits),
                seconds, seconds > 0 ? frames / seconds : 0.0,
                success ? "" : " - replay failed");

    videoModule.EmulationStopping(true);
    for (const auto& [id, channel] : channels) {
        if (channel) {
            channel->Release();
        }
    }
    video->Shutdown();
    videoModule.DestroyVideo(video);
    AppCleanup();
    if (hwnd != nullptr) {
        DestroyWindow(hwnd);
    }
    return success ? 0 : 1;
}
