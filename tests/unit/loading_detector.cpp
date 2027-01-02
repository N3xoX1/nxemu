#include <cstdio>
#include <yuzu_video_core/loading_detector.h>

namespace
{
using VideoCommon::LoadingDetector;
using namespace std::chrono_literals;

constexpr uint64_t MiB = 1 << 20;

int failures = 0;

void Check(bool condition, const char * what)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}
} // namespace

int main()
{
    const LoadingDetector::Clock::time_point start = LoadingDetector::Clock::time_point{} + 1h;
    {
        LoadingDetector detector;
        Check(!detector.OnMap(31 * MiB, start), "a small map is not a loading");
        Check(detector.OnMap(1 * MiB, start + 500ms), "many small maps are a loading");
        Check(!detector.OnMap(64 * MiB, start + 600ms), "a loading is not told again at once");
        Check(detector.OnMap(1 * MiB, start + 800ms), "a loading that goes on is told again");
    }
    {
        LoadingDetector detector;
        bool is_loading = false;
        for (int second = 0; second < 60; ++second)
        {
            is_loading |= detector.OnMap(20 * MiB, start + second * 1100ms);
        }
        Check(!is_loading, "maps spread over time are not a loading");
    }
    {
        LoadingDetector detector;
        Check(detector.OnMap(256 * MiB, start), "one big map is a loading");
        Check(!detector.OnMap(1 * MiB, start + 2s), "the loading ends");
    }
    return failures == 0 ? 0 : 1;
}
