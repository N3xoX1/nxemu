#include "audio_module.h"

AudioModule::AudioModule() :
    m_CreateAudio(dummyCreateAudio),
    m_DestroyAudio(dummyDestroyAudio)
{
}

void AudioModule::UnloadModule()
{
}

bool AudioModule::LoadFunctions()
{
    bool res = true;
    if (!m_lib.GetSymbol("CreateAudio", &m_CreateAudio))
    {
        m_CreateAudio = dummyCreateAudio;
        res = false;
    }
    if (!m_lib.GetSymbol("DestroyAudio", &m_DestroyAudio))
    {
        m_DestroyAudio = dummyDestroyAudio;
        res = false;
    }
    return res;
}

MODULE_TYPE AudioModule::ModuleType() const
{
    return MODULE_TYPE_AUDIO;
}

IAudio * AudioModule::dummyCreateAudio(ISystemModules & /*modules*/)
{
    return nullptr;
}

void AudioModule::dummyDestroyAudio(IAudio * /*audio*/)
{
}
