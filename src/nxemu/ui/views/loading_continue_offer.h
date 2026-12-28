#pragma once
#include <chrono>
#include <optional>

// Whether the loading screen offers to start the game while its shaders compile. Only a compile that takes long
// is worth it: after a look at its pace its whole time is projected. Once made, the offer stays until the compile ends.
class LoadingContinueOffer
{
public:
    using Clock = std::chrono::steady_clock;

    // The first shaders alone are slow: a shorter look takes a quick compile for a long one.
    static constexpr std::chrono::seconds PaceLook = std::chrono::seconds(2);
    static constexpr std::chrono::seconds LongCompile = std::chrono::seconds(5);

    void Reset() { *this = LoadingContinueOffer{}; }

    bool Update(bool compiling, int current, int total, Clock::time_point now = Clock::now())
    {
        if (!compiling || total <= 0 || current >= total)
        {
            Reset();
            return false;
        }
        if (!m_start)
        {
            m_start = now;
            m_first = current;
            return false;
        }
        const Clock::duration elapsed = now - *m_start;
        if (elapsed >= LongCompile)
        {
            m_offered = true;
        }
        else if (elapsed >= PaceLook && current > m_first)
        {
            const double completed = static_cast<double>(current - m_first) / (total - m_first);
            m_offered = m_offered || elapsed >= LongCompile * completed;
        }
        return m_offered;
    }

private:
    std::optional<Clock::time_point> m_start;
    int m_first = 0;
    bool m_offered = false;
};
