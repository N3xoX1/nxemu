#include "host_counter.h"
#ifdef ANDROID
#include <string_view>
#include <sys/system_properties.h>
#endif

#ifdef ANDROID
namespace
{
struct BoardCounterFrequency
{
    const char * board;
    uint32_t frequency;
};

// These boards report a wrong CNTFRQ_EL0.
constexpr BoardCounterFrequency WrongCounterBoards[] = {
    {"s5e9925", 25600000},    // Exynos 2200
    {"exynos2100", 26000000}, // Exynos 2100
    {"exynos9810", 26000000}, // Exynos 9810
    {"s5e8825", 26000000},    // Exynos 1280
};
} // namespace
#endif

uint32_t HostCounterFrequency()
{
#if defined(ARCHITECTURE_arm64)
#ifdef ANDROID
    char buffer[PROP_VALUE_MAX];
    const int length = __system_property_get("ro.product.board", buffer);
    const std::string_view board(buffer, static_cast<size_t>(length));
    for (const BoardCounterFrequency & entry : WrongCounterBoards)
    {
        if (board == entry.board)
        {
            return entry.frequency;
        }
    }
#endif
    uint64_t cntfrq_el0 = 0;
    asm("mrs %[cntfrq_el0], cntfrq_el0" : [cntfrq_el0] "=r"(cntfrq_el0));
    return static_cast<uint32_t>(cntfrq_el0);
#else
    return 0;
#endif
}
