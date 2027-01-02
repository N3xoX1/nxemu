#include "cli_options.h"
#include <chrono>
#include <common/file.h>
#include <common/json.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <nxemu-core/settings/settings.h>
#include <stdexcept>
#include <string>
#include <vector>
#include <yuzu_common/fs/path_util.h>

namespace
{
void Check(bool condition, const char * message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

CliParseResult Parse(std::initializer_list<const char *> args)
{
    std::vector<const char *> argv(args.begin(), args.end());
    return ParseCliArguments(static_cast<int>(argv.size()), argv.data());
}
} // namespace

int main()
{
    const auto directory = std::filesystem::temp_directory_path();
    const auto file = directory / ("nxemu-cli-options-" +
                                   std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".json");
    try
    {
        // Priority 1: positional & named game, UTF-8 non-ASCII, fullscreen/windowed, exit flags, help/version
        {
            const auto r = Parse({"nxemu", "D:\\Games\\Pok\xC3\xA9mon Legends Z-A\xE2\x84\xA2.dnsp"});
            Check(r.ok, "Accept positional UTF-8 non-ASCII game path");
            Check(r.options.gamePath == "D:\\Games\\Pok\xC3\xA9mon Legends Z-A\xE2\x84\xA2.dnsp", "Preserve UTF-8 bytes");
            Check(!r.options.fullscreen.has_value(), "Fullscreen unset by default");
        }
        {
            const auto r = Parse({"nxemu", "-g", "game.nsp", "-f", "--exit-on-stop", "--exit-on-error"});
            Check(r.ok, "Accept Priority 1 flags");
            Check(r.options.gamePath == "game.nsp", "Parse -g");
            Check(r.options.fullscreen.has_value() && *r.options.fullscreen, "Parse -f");
            Check(r.options.exitOnStop && r.options.exitOnError, "Parse exit flags");
        }
        {
            const auto r = Parse({"nxemu", "--windowed", "--", "-weird-game.nsp"});
            Check(r.ok, "Accept -- separator and --windowed");
            Check(r.options.fullscreen.has_value() && !*r.options.fullscreen, "Parse --windowed");
            Check(r.options.gamePath == "-weird-game.nsp", "Accept leading-dash game path after --");
        }
        {
            const auto r = Parse({"nxemu", "--fullscreen", "--windowed"});
            Check(!r.ok, "Reject --fullscreen + --windowed together");
        }
        {
            const auto r = Parse({"nxemu", "--help"});
            Check(r.ok && r.options.showHelp, "Parse --help");
            Check(FormatCliHelp("nxemu").find("--set") != std::string::npos, "Help text documents --set");
        }
        {
            const auto r = Parse({"nxemu", "-v"});
            Check(r.ok && r.options.showVersion, "Parse -v");
        }

        // Priority 2: config, user-dir, user, program, no-confirm-stop, repeatable --set
        {
            const auto r = Parse({"nxemu", "-c", "alt.config", "--user-dir=D:\\data", "-u", "3", "-p", "1",
                                  "--no-confirm-stop", "--set", "nxemu-video.video.vsync_mode=0",
                                  "--set=nxemu-audio.audio.muted=true", "--set", "Core.LogFilter=*:Debug"});
            Check(r.ok, "Accept Priority 2 flags");
            Check(r.options.configFile == "alt.config", "Parse -c");
            Check(r.options.userDir == "D:\\data", "Parse --user-dir=");
            Check(r.options.userIndex.has_value() && *r.options.userIndex == 3, "Parse -u");
            Check(r.options.programIndex.has_value() && *r.options.programIndex == 1, "Parse -p");
            Check(r.options.noConfirmStop, "Parse --no-confirm-stop");
            Check(r.options.settingOverrides.size() == 3, "Collect repeatable --set overrides");
            Check(r.options.settingOverrides[0].value.isInt() && r.options.settingOverrides[0].value.asInt64() == 0, "Parse int --set");
            Check(r.options.settingOverrides[1].value.isBool() && r.options.settingOverrides[1].value.asBool(), "Parse bool --set");
            Check(r.options.settingOverrides[2].value.isString() && r.options.settingOverrides[2].value.asString() == "*:Debug", "Parse string --set");
        }
        {
            Check(!Parse({"nxemu", "--user", "8"}).ok, "Reject out-of-range --user");
            Check(!Parse({"nxemu", "--program", "-1"}).ok, "Reject negative --program");
            Check(!Parse({"nxemu", "--set", "NoDot=1"}).ok, "Reject --set without section.key");
            Check(!Parse({"nxemu", "--set", "Sec..Key=1"}).ok, "Reject --set with empty segment");
        }

        // Priority 3: log-filter, log-file, audio-volume, headless, list-games
        {
            const auto r = Parse({"nxemu", "--headless", "--log-filter", "*:Info", "--log-file", "out.log",
                                  "--audio-volume", "75", "game.xci"});
            Check(r.ok, "Accept Priority 3 flags");
            Check(r.options.headless && r.options.exitOnStop && r.options.exitOnError && r.options.noConfirmStop,
                  "--headless implies exit-on-stop, exit-on-error, no-confirm-stop");
            Check(r.options.logFilter == "*:Info", "Parse --log-filter");
            Check(r.options.logFile == "out.log", "Parse --log-file");
            Check(r.options.audioVolume.has_value() && *r.options.audioVolume == 75, "Parse --audio-volume");
        }
        {
            Check(!Parse({"nxemu", "--headless"}).ok, "Reject --headless without game path");
            Check(!Parse({"nxemu", "--audio-volume", "250"}).ok, "Reject out-of-range --audio-volume");
            const auto r = Parse({"nxemu", "--list-games"});
            Check(r.ok && r.options.listGames, "Accept --list-games without game path");
        }
        {
            const CliParseResult r = Parse({"nxemu", "--replay-inputs", "run.nxmovie", "--stop-after-replay", "game.nx"});
            Check(r.ok && r.options.replayInputs == "run.nxmovie" && r.options.stopAfterReplay, "Parse --replay-inputs");
            Check(Parse({"nxemu", "--record-inputs=run.nxmovie", "game.nx"}).options.recordInputs == "run.nxmovie", "Parse --record-inputs=");
            Check(!Parse({"nxemu", "--record-inputs", "a", "--replay-inputs", "b", "game.nx"}).ok, "Reject recording and replaying together");
            Check(!Parse({"nxemu", "--replay-inputs", "run.nxmovie"}).ok, "Reject --replay-inputs without game path");
            Check(!Parse({"nxemu", "--stop-after-replay", "game.nx"}).ok, "Reject --stop-after-replay without a replay");
        }

        // SettingsStore CLI override priority and non-persistence
        {
            auto & store = SettingsStore::GetInstance();
            store.ClearCliOverrides();
            Check(store.Initialize(file.string().c_str(), directory.string().c_str()), "Initialize isolated store");

            JsonValue video(JsonValueType::Object);
            video["video"]["vsync_mode"] = 2;
            video["video"]["accuracy_level"] = 1;
            store.SetSettings("nxemu-video", video);

            const auto r = Parse({"nxemu", "--set", "nxemu-video.video.vsync_mode=0", "--user", "2", "--audio-volume", "40"});
            Check(r.ok, "Parse overrides for store test");
            ApplyCliSettingsOverrides(r.options, store);

            const JsonValue mergedVideo = store.GetSettings("nxemu-video");
            Check(mergedVideo["video"]["vsync_mode"].asInt64() == 0, "CLI --set overrides global config");
            Check(mergedVideo["video"]["accuracy_level"].asInt64() == 1, "Unoverridden keys preserved");

            const JsonValue mergedGameVideo = store.GetGameSettings("nxemu-video");
            Check(mergedGameVideo["video"]["vsync_mode"].asInt64() == 0, "CLI --set applies over per-game settings");

            const JsonValue mergedOs = store.GetSettings("nxemu-os");
            Check(mergedOs["system"]["current_user"].asInt64() == 2, "--user overrides nxemu-os.system.current_user");
            const JsonValue mergedAudio = store.GetSettings("nxemu-audio");
            Check(mergedAudio["audio"]["volume"].asInt64() == 40, "--audio-volume overrides nxemu-audio.audio.volume");

            // Simulate an unrelated UI save (e.g. RecentFiles) while a CLI override is active on UI.
            const auto uiRun = Parse({"nxemu", "--set", "UI.StartGamesInFullscreen=true"});
            Check(uiRun.ok, "Parse UI --set override");
            ApplyCliSettingsOverrides(uiRun.options, store);
            JsonValue uiWrite(JsonValueType::Object);
            uiWrite["StartGamesInFullscreen"] = true;
            uiWrite["RecentFiles"].Append(JsonValue("game.nsp"));
            store.SetSettings("UI", uiWrite);

            store.Save();
            store.ClearCliOverrides();
            Check(store.Initialize(file.string().c_str(), directory.string().c_str()), "Reload saved config");
            const JsonValue reloaded = store.GetSettings("nxemu-video");
            Check(reloaded["video"]["vsync_mode"].asInt64() == 2, "CLI overrides are never persisted to disk");
            Check(store.GetSettings("nxemu-os").isNull(), "CLI-only section is never persisted to disk");
            Check(store.GetSettings("nxemu-audio").isNull(), "--audio-volume is never persisted to disk");
            const JsonValue reloadedUi = store.GetSettings("UI");
            Check(reloadedUi["RecentFiles"].size() == 1 && reloadedUi["RecentFiles"][0].asString() == "game.nsp",
                  "Unrelated UI save persists RecentFiles");
            Check(!reloadedUi.isMember("StartGamesInFullscreen"),
                  "Overridden UI key does not leak into saved config");

            // Desktop --user-dir isolation: SetAppDirectory must redirect NAND/SDMC/shaders/logs.
            const auto customUserDir = directory / ("nxemu-cli-userdir-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
            Common::FS::SetAppDirectory(Common::FS::PathToUTF8String(customUserDir));
            Check(Common::FS::GetYuzuPath(Common::FS::YuzuPath::YuzuDir) == customUserDir, "SetAppDirectory honors custom root");
            Check(Common::FS::GetYuzuPath(Common::FS::YuzuPath::NANDDir) == customUserDir / "nand", "NANDDir isolated under custom root");
            Check(Common::FS::GetYuzuPath(Common::FS::YuzuPath::SDMCDir) == customUserDir / "sdmc", "SDMCDir isolated under custom root");
            Check(Common::FS::GetYuzuPath(Common::FS::YuzuPath::ShaderDir) == customUserDir / "shader", "ShaderDir isolated under custom root");
            Check(Common::FS::GetYuzuPath(Common::FS::YuzuPath::LogDir) == customUserDir / "log", "LogDir isolated under custom root");
            std::error_code cleanupErr;
            std::filesystem::remove_all(customUserDir, cleanupErr);

            std::filesystem::remove(file);
        }

        {
            {
                std::ofstream config(file);
                config << R"({"nxemu-os":{"audio":{"mode":1,"volume":55,"muted":true},"system":{"current_user":1}},)"
                       << R"("nxemu-audio":{"audio":{"muted":false}}})";
            }
            SettingsStore & store = SettingsStore::GetInstance();
            store.ClearCliOverrides();
            Check(store.Initialize(file.string().c_str(), directory.string().c_str()), "Initialize store with old audio settings");
            const JsonValue os = store.GetSettings("nxemu-os");
            const JsonValue audio = store.GetSettings("nxemu-audio");
            Check(audio["audio"]["volume"].asInt64() == 55, "Old audio volume moves to nxemu-audio");
            Check(!audio["audio"]["muted"].asBool(), "A value nxemu-audio already has is kept");
            Check(!os["audio"].isMember("volume") && !os["audio"].isMember("muted"), "Moved audio settings leave nxemu-os");
            Check(os["audio"]["mode"].asInt64() == 1, "The system audio mode stays in nxemu-os");
            Check(os["system"]["current_user"].asInt64() == 1, "Other nxemu-os settings are untouched");
            std::filesystem::remove(file);
        }
    }
    catch (const std::exception & error)
    {
        std::error_code ignored;
        std::filesystem::remove(file, ignored);
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
