#include "video_module.h"

VideoModule::VideoModule() :
    m_CreateVideo(dummyCreateVideo),
    m_DestroyVideo(dummyDestroyVideo)
{
}

void VideoModule::UnloadModule(void)
{
    m_CreateVideo = dummyCreateVideo;
    m_DestroyVideo = dummyDestroyVideo;
}

bool VideoModule::LoadFunctions(void)
{
    bool res = true;
    if (!m_lib.GetSymbol("CreateVideo", &m_CreateVideo))
    {
        m_CreateVideo = dummyCreateVideo;
        res = false;
    }
    if (!m_lib.GetSymbol("DestroyVideo", &m_DestroyVideo))
    {
        m_DestroyVideo = dummyDestroyVideo;
        res = false;
    }
    return res;
}

MODULE_TYPE VideoModule::ModuleType() const
{
    return MODULE_TYPE_VIDEO;
}

IVideo * VideoModule::dummyCreateVideo(IRenderWindow & /*RenderWindow*/, ISystemModules & /*modules*/)
{
    return nullptr;
}

void VideoModule::dummyDestroyVideo(IVideo * /*Video*/)
{
}
