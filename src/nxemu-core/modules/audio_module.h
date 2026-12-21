#pragma once
#include "module_base.h"
#include <nxemu-module-spec/audio.h>

class AudioModule :
    public ModuleBase
{
public:
    typedef IAudio *(CALL * tyCreateAudio)(ISystemModules & modules);
    typedef void(CALL * tyDestroyAudio)(IAudio * audio);

    AudioModule();
    ~AudioModule() = default;

    IAudio * CreateAudio(ISystemModules & modules) const
    {
        return m_CreateAudio(modules);
    }
    void DestroyAudio(IAudio * audio) const
    {
        m_DestroyAudio(audio);
    }

protected:
    void UnloadModule(void);
    bool LoadFunctions(void);
    MODULE_TYPE ModuleType() const;

private:
    AudioModule(const AudioModule &) = delete;
    AudioModule & operator=(const AudioModule &) = delete;

    static IAudio * CALL dummyCreateAudio(ISystemModules & modules);
    static void CALL dummyDestroyAudio(IAudio * audio);

    tyCreateAudio m_CreateAudio;
    tyDestroyAudio m_DestroyAudio;
};
