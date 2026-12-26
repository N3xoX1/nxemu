// SPDX-License-Identifier: GPL-2.0-or-later
// Offline NXShader tool.
//   nxshader_tool export <title cache> <game folder> <base|-> <update|-> <version folder> <output> [previous]
//   nxshader_tool basepack <game folder> <base> <update|-> <title hex> <session file> <output>
//   nxshader_tool clean <input> <output> <title hex>
//   nxshader_tool harvest <game folder> <base> <update|-> <title hex>
//   nxshader_tool inspect <file> <title hex>
//   nxshader_tool import <file> <game folder> <title hex> [context]
//   nxshader_tool json <file> <title hex> <output.json>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include "common/json.h"
#include "video_settings.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/shader_profile.h"
#include "yuzu_video_core/shader_profile_codec.h"
#include "yuzu_video_core/shader_profile_compact.h"
#include "yuzu_video_core/shader_profile_context.h"
#include "yuzu_video_core/shader_profile_discovery.h"
#include "yuzu_video_core/shader_profile_export.h"
#include "yuzu_video_core/shader_profile_pairs.h"

VideoSettings videoSettings{};
namespace Common::Log {
LogLevel g_classLevel[static_cast<uint8_t>(LogClass::Count)]{};
void FmtLogMessageImpl(LogClass, LogLevel, const char*, unsigned int, const char*, const char*, const fmt::format_args&) {}
}
void assert_fail_impl(const char *, uint32_t, const char *, const char *) { throw std::runtime_error("renderer assertion"); }
[[noreturn]] void unreachable_impl(const char *, uint32_t, const char *, const char *) { throw std::runtime_error("renderer unreachable"); }

using namespace VideoCommon;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

static std::string ReadAll(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("cannot open " + path.string());
    return std::string((std::istreambuf_iterator<char>(file)), {});
}
static void WriteAll(const fs::path& path, std::string_view bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!out) throw std::runtime_error("cannot write " + path.string());
}
static double Since(Clock::time_point start) {
    return std::chrono::duration<double>(Clock::now() - start).count();
}
static void Print(const ShaderProfile::ProfileInspection& r) {
    std::cout << "graphics " << r.graphics << ", compute " << r.compute << ", programs " << r.programs
              << ", environments " << r.environments << ", versions " << r.versions << ", unresolved " << r.unresolved
              << ", bytes " << r.bytes << '\n';
    // Drawn in play only when every predicted recipe was seen drawn: nothing in the file is a guess.
    if (r.synthetic == r.played)
        std::cout << "origin: drawn in play only"
                  << (r.synthetic ? " (" + std::to_string(r.played) + " predicted, all seen drawn)" : std::string()) << '\n';
    else
        std::cout << "origin: holds " << r.synthetic - r.played << " predicted recipes never seen drawn (" << r.played
                  << " more seen drawn)\n";
}

// The files of an extracted game: exefs/ and romfs/, with optional base/, updates/<version>/ and dlc/.
// The latest update's files replace those of the base.
static ShaderProfile::LooseFiles ExtractedGame(const fs::path& root) {
    if (!fs::is_directory(root)) throw std::runtime_error("not a directory: " + root.string());
    const auto first = [](std::initializer_list<fs::path> folders) {
        for (const fs::path& folder : folders) if (fs::is_directory(folder)) return folder;
        return fs::path{};
    };
    std::map<std::string, fs::path> romfs, exefs;
    const auto collect = [](const fs::path& folder, const std::string& prefix, std::map<std::string, fs::path>& files) {
        if (!fs::is_directory(folder)) return;
        for (const fs::directory_entry& entry : fs::recursive_directory_iterator(folder))
            if (entry.is_regular_file() && entry.file_size()) files[prefix + fs::relative(entry.path(), folder).generic_string()] = entry.path();
    };
    fs::path update = root / "updates" / "none";
    unsigned long long latest = 0;
    if (fs::is_directory(root / "updates"))
        for (const fs::directory_entry& entry : fs::directory_iterator(root / "updates")) {
            const std::string name = entry.path().filename().string();
            if (!entry.is_directory() || name.empty() || name.size() > 18 || name.find_first_not_of("0123456789") != std::string::npos) continue;
            if (const unsigned long long version = std::stoull(name); version >= latest) latest = version, update = entry.path();
        }
    collect(first({update / "exefs", root / "base/exefs", root / "base/program/0/exefs", root / "exefs"}), "", exefs);
    collect(first({root / "base/romfs", root / "base/program/0/romfs", root / "romfs"}), "/", romfs);
    collect(update / "romfs", "/", romfs);
    if (fs::is_directory(root / "dlc"))
        for (const fs::directory_entry& entry : fs::recursive_directory_iterator(root / "dlc"))
            if (entry.is_directory() && entry.path().filename() == "romfs")
                collect(entry.path(), "/dlc/" + fs::relative(entry.path().parent_path(), root / "dlc").generic_string() + "/", romfs);
    const auto open = [](const std::map<std::string, fs::path>& files) {
        std::vector<ShaderProfile::LooseFile> result;
        for (const auto& [name, path] : files)
            result.push_back({name, fs::file_size(path), [path](std::uint64_t offset, std::uint64_t size) {
                std::ifstream in(path, std::ios::binary);
                std::string bytes(static_cast<size_t>(size), '\0');
                in.seekg(static_cast<std::streamoff>(offset));
                if (!in.read(bytes.data(), static_cast<std::streamsize>(size))) throw std::runtime_error("cannot read " + path.string());
                return bytes;
            }});
        return result;
    };
    return {open(exefs), open(romfs)};
}

int BasePack(int argc, char** argv);
int PairPack(int argc, char** argv);

int main(int argc, char** argv) try {
    if (argc < 2) return 2;
    const std::string command = argv[1];
    if (command == "basepack") return BasePack(argc, argv);
    if (command == "pairs") return PairPack(argc, argv);
    // clean <in> <out> <title>: what an export from play keeps of a file (no unconfirmed guesses).
    if (command == "clean" && argc == 5) {
        const auto title = std::stoull(argv[4], nullptr, 16);
        auto profile = ShaderProfile::DecodeCompact(ShaderProfile::Unpack(ReadAll(fs::u8path(argv[2]))), title);
        const auto dropped = ShaderProfile::DropUnconfirmed(profile);
        ShaderProfile::TrimToLimits(profile, profile["source_context"].asString(), ShaderProfile::ProfileLimits{});
        const auto bytes = ShaderProfile::PackCompact(profile, 19);
        ShaderProfile::Publish(fs::u8path(argv[3]), bytes);
        std::cout << "left out " << dropped << " unconfirmed predicted recipes\n";
        Print(ShaderProfile::InspectCompact(ShaderProfile::Unpack(bytes), title));
        return 0;
    }
    if (command == "export" && (argc == 8 || argc == 9)) {
        const fs::path cache = fs::u8path(argv[2]);
        ShaderProfile::ExportOptions options;
        options.cache = cache / "vulkan.nxc";
        options.recording = ShaderProfile::VersionsDirectory(cache) / fs::u8path(argv[6]) / "recipes.nxr";
        options.context = ShaderProfile::RecordingContext(options.recording);
        options.game_root = fs::u8path(argv[3]);
        // "-": found from the recording.
        if (std::string_view(argv[4]) != "-") options.base = argv[4];
        if (std::string_view(argv[5]) != "-") options.update = argv[5];
        options.automatic_sources = true;
        options.output = fs::u8path(argv[7]);
        options.index = options.output;
        options.index += ".index.json";
        options.compact = true;
        options.allow_partial = true;
        options.compression_level = 19;
        if (argc == 9) options.previous = fs::u8path(argv[8]);
        // As an export from play in the emulator: predicted recipes never drawn are left out.
        options.drop_unconfirmed = true;
        // The title folder is named after the title.
        options.title_id = std::stoull(cache.filename().string(), nullptr, 16);
        const auto start = Clock::now();
        const auto r = ShaderProfile::Export(options);
        std::cout << "export: " << r.programs << " programs, " << r.graphics << " graphics, " << r.compute
                  << " compute, inherited " << r.inherited << ", missing " << r.missing << ", left out unconfirmed "
                  << r.dropped_unconfirmed << ", left out unrepresentable " << r.dropped_unrepresentable << ", "
                  << fs::file_size(options.output)
                  << " bytes, " << Since(start) << " s\n";
        return 0;
    }
    if ((command == "harvest" && (argc == 6 || argc == 7)) || (command == "harvest-dir" && (argc == 3 || argc == 4))) {
        // harvest <game folder> <base> <update|-> <title> [list]
        // harvest-dir <extracted game folder> [list]
        const auto start = Clock::now();
        ShaderProfile::HarvestReport r;
        const char* list_path = nullptr;
        if (command == "harvest-dir") {
            r = ShaderProfile::HarvestPrograms(ExtractedGame(fs::u8path(argv[2])));
            if (argc == 4) list_path = argv[3];
        } else {
            ShaderProfile::ExportOptions options;
            options.game_root = fs::u8path(argv[2]);
            options.base = argv[3];
            if (std::string_view(argv[4]) != "-") options.update = argv[4];
            options.title_id = std::stoull(argv[5], nullptr, 16);
            r = ShaderProfile::HarvestPrograms(options);
            if (argc == 7) list_path = argv[6];
        }
        std::map<std::pair<int, int>, size_t> kinds;
        for (const auto& [key, program] : r.programs) ++kinds[{program.platform, program.stage}];
        std::cout << "harvest: " << r.files << " files, " << (r.read_bytes >> 20) << " MiB read, " << (r.decoded_bytes >> 20)
                  << " MiB decoded, " << r.containers << " containers, " << r.occurrences << " programs found (" << r.by_content
                  << " by content), " << r.programs.size() << " distinct, " << r.groups.size() << " groups (" << r.debug_groups << " debug views left out), " << r.errors.size()
                  << " errors, " << Since(start) << " s\n";
        static constexpr const char* StageNames[]{"vertex A", "vertex", "tess control", "tess eval", "geometry",
                                                  "fragment", "compute", "task", "mesh"};
        for (const auto& [kind, n] : kinds)
            std::cout << "  switch " << kind.first << ' ' << StageNames[kind.second] << ": " << n << '\n';
        for (const auto& [format, n] : r.formats) std::cout << "  " << format << " files: " << n << '\n';
        if (list_path) {
            std::string list;
            for (const auto& [reference, key] : r.references)
                list += "P\t" + reference + '\t' + StageNames[r.programs.at(key).stage] + '\t' + key + '\n';
            for (const auto& [key, program] : r.programs)
                if (program.reference.empty()) list += std::string("P\t-\t") + StageNames[program.stage] + '\t' + key + '\n';
            // Sets made up from programs stored one by one: likely ones, then the others
            for (const VideoCommon::ShaderProfile::MatchedSet& set : VideoCommon::ShaderProfile::MatchedSets(r)) {
                list += set.unlikely ? "U" : "M";
                for (const std::string& key : set.programs) list += '\t' + key;
                list += '\n';
            }
            for (const std::vector<std::string>& group : r.groups) {
                list += 'G';
                for (const std::string& key : group) list += '\t' + key;
                list += '\n';
            }
            WriteAll(fs::u8path(list_path), list);
        }
        std::map<std::string, size_t> errors;
        for (const auto& error : r.errors) ++errors[error.substr(error.find(": ") + 2)];
        for (const auto& [error, n] : errors) std::cout << "  error x" << n << ": " << error << '\n';
        return 0;
    }
    if (command == "inspect" && argc == 4) {
        Print(ShaderProfile::Inspect(fs::u8path(argv[2]), std::stoull(argv[3], nullptr, 16)));
        return 0;
    }
    if (command == "json" && argc == 5) {
        const auto profile =
            ShaderProfile::DecodeCompact(ShaderProfile::Unpack(ReadAll(fs::u8path(argv[2]))), std::stoull(argv[3], nullptr, 16));
        WriteAll(fs::u8path(argv[4]), ShaderProfile::Canonical(profile));
        return 0;
    }
    if (command == "import" && (argc == 5 || argc == 6)) {
        const auto title = std::stoull(argv[4], nullptr, 16);
        const auto payload = ShaderProfile::Unpack(ReadAll(fs::u8path(argv[2])));
        const std::string context = argc == 6 ? argv[5] : "";
        ShaderProfile::ImportReport report;
        const auto start = Clock::now();
        const auto recipes = ShaderProfile::ReadCompact(payload, fs::u8path(argv[3]), title, nullptr, nullptr, {}, &report,
                                                        context, nullptr, nullptr, true);
        size_t graphics{}, compute{};
        for (const auto& recipe : recipes) (recipe.compute ? compute : graphics)++;
        std::cout << "import: " << recipes.size() << " recipes (" << graphics << " graphics, " << compute
                  << " compute), skipped " << report.skipped << ", missing resources " << report.missing_resources
                  << ", incompatible " << report.incompatible_resources << ", " << Since(start) << " s\n";
        return 0;
    }
    std::cerr << "usage: see nxshader_tool.cpp\n";
    return 2;
} catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << '\n';
    return 1;
}
