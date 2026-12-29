#include "nxemu/ui/views/load_stage.h"
#include "nxemu/ui/views/loading_continue_offer.h"
#include "yuzu_video_core/native_compile.h"
#include <stdexcept>

void Check(bool value, const char * what)
{
    if (!value) throw std::runtime_error(what);
}

void Offer()
{
    using namespace std::chrono;
    const LoadingContinueOffer::Clock::time_point start{};
    LoadingContinueOffer offer;
    // Preparing shaders, however long it takes, offers nothing.
    for (int s = 0; s < 60; ++s) Check(!offer.Update(false, s, 100, start + seconds(s)), "offered without a compile");
    // The delay counts from the compile, not from the loading.
    Check(!offer.Update(true, 60, 1000, start + seconds(60)), "offered at once");
    Check(!offer.Update(true, 70, 1000, start + milliseconds(61900)), "offered before the look at the pace");
    Check(offer.Update(true, 80, 1000, start + seconds(62)), "a long compile not offered");
    Check(offer.Update(true, 990, 1000, start + seconds(63)), "the offer did not stay");
    Check(!offer.Update(true, 1000, 1000, start + seconds(64)), "offered after the end");
    // A compile about to end is not worth a button.
    Check(!offer.Update(true, 0, 100, start), "offered at once");
    Check(!offer.Update(true, 90, 100, start + seconds(2)), "a short compile offered");
    Check(!offer.Update(false, 95, 100, start + seconds(3)), "offered after the compile");
    // One long shader first: no pace to project, so only the time counts.
    Check(!offer.Update(true, 0, 100, start), "offered at once");
    Check(!offer.Update(true, 0, 100, start + milliseconds(4900)), "offered without a pace");
    Check(offer.Update(true, 0, 100, start + seconds(5)), "a stuck compile not offered");
}

void Stages()
{
    for (const LoadStage stage : {LoadStage::Compile, LoadStage::BuildProfile, LoadStage::BuildGame})
        Check(IsCompiling(stage), "a compile without its button");
    for (const LoadStage stage : {LoadStage::Game, LoadStage::Shaders, LoadStage::Launch, LoadStage::ReadProfile, LoadStage::ImportProfile, LoadStage::SearchGame})
        Check(!IsCompiling(stage), "a button without a compile");
}

void Detector()
{
    using namespace std::chrono;
    using VideoCore::CompileDetector;
    const milliseconds reload(0), compile = CompileDetector::CompileTime;
    CompileDetector detector;
    // Every worker's first build waits for the driver.
    for (int i = 0; i < 16; ++i) detector.Add(compile * 5);
    for (int i = 0; i < 1000; ++i)
    {
        // One slow reload in four: a busy computer, not a compile.
        detector.Add(i % 4 == 0 ? compile * 3 : reload);
        Check(!detector.Compiling(), "a reload taken for a compile");
    }
    // New shaders after those the driver kept.
    int needed = 0;
    while (!detector.Compiling() && needed < 100)
    {
        detector.Add(compile);
        ++needed;
    }
    Check(needed <= static_cast<int>(CompileDetector::Window) / 2, "a compile noticed late");
    for (int i = 0; i < 100; ++i) detector.Add(reload);
    Check(detector.Compiling(), "the compile forgotten");
}

int main()
{
    Offer();
    Stages();
    Detector();
}
