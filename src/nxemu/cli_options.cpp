#include "cli_options.h"
#include <cerrno>
#include <cstdlib>
#include <limits>
#include <nxemu-core/settings/settings.h>
#include <sstream>
#include <string_view>

namespace
{
bool ParseInt32(const std::string & text, int32_t & out)
{
    if (text.empty())
    {
        return false;
    }
    char * end = nullptr;
    errno = 0;
    const long long parsed = std::strtoll(text.c_str(), &end, 10);
    if (errno != 0 || end == text.c_str() || *end != '\0')
    {
        return false;
    }
    if (parsed < std::numeric_limits<int32_t>::min() || parsed > std::numeric_limits<int32_t>::max())
    {
        return false;
    }
    out = static_cast<int32_t>(parsed);
    return true;
}

bool ParseSetSpec(const std::string & spec, CliSettingOverride & out, std::string & error)
{
    const size_t eq = spec.find('=');
    if (eq == std::string::npos || eq == 0)
    {
        error = "Invalid --set format (expected Section.Key=Value): " + spec;
        return false;
    }
    const std::string lhs = spec.substr(0, eq);
    const std::string rhs = spec.substr(eq + 1);
    const size_t sep = lhs.find_first_of(".\\");
    if (sep == std::string::npos || sep == 0 || sep + 1 >= lhs.size())
    {
        error = "Invalid --set key (expected Section.Key=Value): " + spec;
        return false;
    }
    const std::string section = lhs.substr(0, sep);
    const std::string keyPath = lhs.substr(sep + 1);

    // Reject empty segments such as "Section..Key" or trailing separator.
    size_t start = 0;
    while (start <= keyPath.size())
    {
        const size_t next = keyPath.find_first_of(".\\", start);
        const size_t len = (next == std::string::npos ? keyPath.size() : next) - start;
        if (len == 0)
        {
            error = "Invalid --set key (empty path segment): " + spec;
            return false;
        }
        if (next == std::string::npos)
        {
            break;
        }
        start = next + 1;
    }

    out.section = section;
    out.keyPath = keyPath;
    out.value = ParseCliSettingValue(rhs);
    return true;
}

CliParseResult Fail(const std::string & message)
{
    CliParseResult result;
    result.ok = false;
    result.error = message;
    return result;
}
} // namespace

JsonValue ParseCliSettingValue(const std::string & raw)
{
    if (raw == "true")
    {
        return JsonValue(true);
    }
    if (raw == "false")
    {
        return JsonValue(false);
    }
    if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"')
    {
        JsonReader reader;
        JsonValue parsed;
        if (reader.Parse(raw.data(), raw.data() + raw.size(), parsed) && parsed.isString())
        {
            return parsed;
        }
        return JsonValue(raw.substr(1, raw.size() - 2));
    }
    if (!raw.empty())
    {
        char * end = nullptr;
        errno = 0;
        const long long intVal = std::strtoll(raw.c_str(), &end, 10);
        if (errno == 0 && end != raw.c_str() && *end == '\0')
        {
            return JsonValue(static_cast<int64_t>(intVal));
        }

        if (raw.find('.') != std::string::npos || raw.find('e') != std::string::npos || raw.find('E') != std::string::npos)
        {
            char * dblEnd = nullptr;
            errno = 0;
            const double dblVal = std::strtod(raw.c_str(), &dblEnd);
            if (errno == 0 && dblEnd != raw.c_str() && *dblEnd == '\0')
            {
                return JsonValue(dblVal);
            }
        }
    }
    return JsonValue(raw);
}

CliParseResult ParseCliArguments(int argc, const char * const * argv)
{
    CliParseResult result;
    CliOptions & opts = result.options;
    bool positionalOnly = false;
    bool sawFullscreen = false;
    bool sawWindowed = false;

    for (int i = 1; i < argc; ++i)
    {
        if (argv[i] == nullptr)
        {
            continue;
        }
        const std::string arg = argv[i];
        if (!positionalOnly && arg == "--")
        {
            positionalOnly = true;
            continue;
        }

        if (positionalOnly || arg.empty() || arg[0] != '-')
        {
            if (!opts.gamePath.empty())
            {
                return Fail("Unexpected command-line argument: " + arg);
            }
            opts.gamePath = arg;
            continue;
        }

        std::string flag = arg;
        std::optional<std::string> inlineValue;
        const size_t eq = arg.find('=');
        if (eq != std::string::npos)
        {
            flag = arg.substr(0, eq);
            inlineValue = arg.substr(eq + 1);
        }

        const auto requireValue = [&](std::string & out) -> bool {
            if (inlineValue.has_value())
            {
                out = *inlineValue;
                return true;
            }
            if (i + 1 >= argc || argv[i + 1] == nullptr)
            {
                return false;
            }
            out = argv[++i];
            return true;
        };

        const auto rejectInlineValue = [&]() -> bool {
            return !inlineValue.has_value();
        };

        if (flag == "-h" || flag == "--help")
        {
            if (!rejectInlineValue()) return Fail("Unexpected value for " + flag + ".");
            opts.showHelp = true;
        }
        else if (flag == "-v" || flag == "--version")
        {
            if (!rejectInlineValue()) return Fail("Unexpected value for " + flag + ".");
            opts.showVersion = true;
        }
        else if (flag == "-g" || flag == "--game")
        {
            if (!requireValue(opts.gamePath) || opts.gamePath.empty())
            {
                return Fail("Missing value for " + flag + ".");
            }
        }
        else if (flag == "-f" || flag == "--fullscreen")
        {
            if (!rejectInlineValue()) return Fail("Unexpected value for " + flag + ".");
            sawFullscreen = true;
            opts.fullscreen = true;
        }
        else if (flag == "--windowed")
        {
            if (!rejectInlineValue()) return Fail("Unexpected value for " + flag + ".");
            sawWindowed = true;
            opts.fullscreen = false;
        }
        else if (flag == "--exit-on-stop")
        {
            if (!rejectInlineValue()) return Fail("Unexpected value for " + flag + ".");
            opts.exitOnStop = true;
        }
        else if (flag == "--exit-on-error")
        {
            if (!rejectInlineValue()) return Fail("Unexpected value for " + flag + ".");
            opts.exitOnError = true;
        }
        else if (flag == "-c" || flag == "--config")
        {
            if (!requireValue(opts.configFile) || opts.configFile.empty())
            {
                return Fail("Missing value for " + flag + ".");
            }
        }
        else if (flag == "--user-dir")
        {
            if (!requireValue(opts.userDir) || opts.userDir.empty())
            {
                return Fail("Missing value for " + flag + ".");
            }
        }
        else if (flag == "-u" || flag == "--user")
        {
            std::string raw;
            int32_t value = 0;
            if (!requireValue(raw) || !ParseInt32(raw, value) || value < 0 || value > 7)
            {
                return Fail("Invalid value for " + flag + " (expected integer 0-7).");
            }
            opts.userIndex = value;
        }
        else if (flag == "-p" || flag == "--program")
        {
            std::string raw;
            int32_t value = 0;
            if (!requireValue(raw) || !ParseInt32(raw, value) || value < 0)
            {
                return Fail("Invalid value for " + flag + " (expected non-negative integer).");
            }
            opts.programIndex = value;
        }
        else if (flag == "--no-confirm-stop")
        {
            if (!rejectInlineValue()) return Fail("Unexpected value for " + flag + ".");
            opts.noConfirmStop = true;
        }
        else if (flag == "--record-inputs")
        {
            if (!requireValue(opts.recordInputs) || opts.recordInputs.empty())
            {
                return Fail("Missing value for --record-inputs.");
            }
        }
        else if (flag == "--replay-inputs")
        {
            if (!requireValue(opts.replayInputs) || opts.replayInputs.empty())
            {
                return Fail("Missing value for --replay-inputs.");
            }
        }
        else if (flag == "--stop-after-replay")
        {
            if (!rejectInlineValue()) return Fail("Unexpected value for --stop-after-replay.");
            opts.stopAfterReplay = true;
        }
        else if (flag == "--set")
        {
            std::string raw;
            if (!requireValue(raw))
            {
                return Fail("Missing value for --set.");
            }
            CliSettingOverride ov;
            std::string parseError;
            if (!ParseSetSpec(raw, ov, parseError))
            {
                return Fail(parseError);
            }
            opts.settingOverrides.push_back(std::move(ov));
        }
        else if (flag == "--log-filter")
        {
            if (!requireValue(opts.logFilter))
            {
                return Fail("Missing value for --log-filter.");
            }
        }
        else if (flag == "--log-file")
        {
            if (!requireValue(opts.logFile) || opts.logFile.empty())
            {
                return Fail("Missing value for --log-file.");
            }
        }
        else if (flag == "--audio-volume")
        {
            std::string raw;
            int32_t value = 0;
            if (!requireValue(raw) || !ParseInt32(raw, value) || value < 0 || value > 200)
            {
                return Fail("Invalid value for --audio-volume (expected integer 0-200).");
            }
            opts.audioVolume = value;
        }
        else if (flag == "--headless")
        {
            if (!rejectInlineValue()) return Fail("Unexpected value for --headless.");
            opts.headless = true;
        }
        else if (flag == "--list-games")
        {
            if (!rejectInlineValue()) return Fail("Unexpected value for --list-games.");
            opts.listGames = true;
        }
        else if (flag == "--nxshader-import")
        {
            if (!requireValue(opts.nxshaderImport))
            {
                return Fail("Missing value for NXShader argument.");
            }
        }
        else if (flag == "--nxshader-game-root")
        {
            if (!requireValue(opts.nxshaderGameRoot))
            {
                return Fail("Missing value for NXShader argument.");
            }
        }
        else if (flag == "--nxshader-record")
        {
            if (!requireValue(opts.nxshaderRecord))
            {
                return Fail("Missing value for NXShader argument.");
            }
        }
        else
        {
            return Fail("Unknown command-line argument: " + arg);
        }
    }

    if (sawFullscreen && sawWindowed)
    {
        return Fail("--fullscreen and --windowed cannot be used together.");
    }

    if (!opts.recordInputs.empty() && !opts.replayInputs.empty())
    {
        return Fail("--record-inputs and --replay-inputs cannot be used together.");
    }
    if ((!opts.recordInputs.empty() || !opts.replayInputs.empty()) && opts.gamePath.empty())
    {
        return Fail("--record-inputs and --replay-inputs require a game path.");
    }
    if (opts.stopAfterReplay && opts.replayInputs.empty())
    {
        return Fail("--stop-after-replay requires --replay-inputs.");
    }

    if (opts.headless)
    {
        opts.exitOnStop = true;
        opts.exitOnError = true;
        opts.noConfirmStop = true;
        if (!opts.showHelp && !opts.showVersion && !opts.listGames && opts.gamePath.empty())
        {
            return Fail("--headless requires a game path.");
        }
    }

    return result;
}

std::string FormatCliHelp(const char * programName)
{
    const char * prog = (programName != nullptr && programName[0] != '\0') ? programName : "nxemu";
    std::ostringstream out;
    out << "Usage: " << prog << " [options] [game-path]\n"
        << "\n"
        << "Launch options:\n"
        << "  -g, --game <path>            Game file to launch (also accepted as positional argument)\n"
        << "  -f, --fullscreen             Start the game in fullscreen (session only)\n"
        << "      --windowed               Start the game windowed (session only)\n"
        << "      --exit-on-stop           Exit NXEmu when the game stops\n"
        << "      --exit-on-error          Write load errors to stderr and exit non-zero\n"
        << "      --no-confirm-stop        Do not ask for confirmation when stopping or exiting\n"
        << "  -h, --help                   Show this help message and exit\n"
        << "  -v, --version                Show version information and exit\n"
        << "\n"
        << "Configuration overrides (not saved to disk):\n"
        << "  -c, --config <path>          Use an alternate NxEmu.config file\n"
        << "      --user-dir <dir>         Use an alternate user data directory\n"
        << "  -u, --user <0-7>             Select user profile index for this session\n"
        << "  -p, --program <index>        Select multi-program title index to launch\n"
        << "      --set <Sec.Key=Value>    Override any config value (repeatable)\n"
        << "\n"
        << "Automation and logging:\n"
        << "      --log-filter <filter>    Override the log filter for this session\n"
        << "      --log-file <path>        Write logs to a custom file path\n"
        << "      --audio-volume <0-200>   Override audio volume for this session\n"
        << "      --headless               Run without showing a window (implies --exit-on-stop,\n"
        << "                               --exit-on-error, --no-confirm-stop)\n"
        << "      --list-games             Print the game library as JSON to stdout and exit\n"
        << "\n"
        << "Input recording (docs/input-movies.md):\n"
        << "      --record-inputs <path>   Record the player's inputs from the start of the game\n"
        << "      --replay-inputs <path>   Play recorded inputs from the start of the game\n"
        << "      --stop-after-replay      Stop the game when the recorded inputs end\n"
        << "\n"
        << "Shader tools:\n"
        << "      --nxshader-import <path>\n"
        << "      --nxshader-game-root <dir>\n"
        << "      --nxshader-record <path>\n";
    return out.str();
}

void ApplyCliSettingsOverrides(const CliOptions & options, SettingsStore & store)
{
    for (const CliSettingOverride & ov : options.settingOverrides)
    {
        store.SetCliOverride(ov.section.c_str(), ov.keyPath.c_str(), ov.value);
    }
    if (options.userIndex.has_value())
    {
        store.SetCliOverride("nxemu-os", "system.current_user", JsonValue(*options.userIndex));
    }
    if (options.audioVolume.has_value())
    {
        store.SetCliOverride("nxemu-audio", "audio.volume", JsonValue(*options.audioVolume));
    }
}
