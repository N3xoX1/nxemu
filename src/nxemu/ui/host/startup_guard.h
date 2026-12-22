#pragma once
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

// Remembers in a file whether NXEmu reached its first frame. A start that did not is followed by one
// without Vulkan's implicit layers (overlays, GPU switchers): if that one works, they stay off for
// this version of NXEmu, otherwise the next start uses them again.
class StartupGuard
{
public:
    StartupGuard(std::filesystem::path file, std::string version) :
        m_file(std::move(file)),
        m_version(std::move(version))
    {
    }

    void Begin()
    {
        std::string version, state;
        {
            std::ifstream input(m_file);
            std::getline(input, version);
            std::getline(input, state);
        }
        const bool known = version == m_version;
        m_previousFailed = known && (state == kStarting || state == kStartingWithoutLayers);
        m_layersOff = known && (state == kStarting || state == kLayersOff);
        Write(m_layersOff ? kStartingWithoutLayers : kStarting);
    }

    void Completed()
    {
        if (m_completed)
        {
            return;
        }
        m_completed = true;
        if (m_layersOff)
        {
            Write(kLayersOff);
            return;
        }
        std::error_code error;
        std::filesystem::remove(m_file, error);
    }

    bool PreviousFailed() const
    {
        return m_previousFailed;
    }
    bool LayersOff() const
    {
        return m_layersOff;
    }

private:
    static constexpr const char * kStarting = "starting";
    static constexpr const char * kStartingWithoutLayers = "starting without layers";
    static constexpr const char * kLayersOff = "layers off";

    void Write(const char * state) const
    {
        std::ofstream(m_file, std::ios::trunc) << m_version << '\n' << state << '\n';
    }

    std::filesystem::path m_file;
    std::string m_version;
    bool m_previousFailed = false;
    bool m_layersOff = false;
    bool m_completed = false;
};
