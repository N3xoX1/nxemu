// SPDX-License-Identifier: GPL-2.0-or-later
#include "yuzu_video_core/shader_profile_parallel.h"
#include "common/stack_thread.h"
#include <algorithm>
#include <atomic>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

namespace VideoCommon::ShaderProfile
{
void Parallel(size_t count, const std::function<void(size_t)> & work)
{
    std::atomic<size_t> next{};
    std::mutex mutex;
    std::exception_ptr failure;
    const auto run = [&] {
        for (size_t i; (i = next++) < count;)
            try
            {
                work(i);
            }
            catch (...)
            {
                const std::scoped_lock lock{mutex};
                if (!failure) failure = std::current_exception();
                next = count;
            }
    };
    // Each thread may hold a large file and what it decodes to. Some of the work translates shaders,
    // which needs more stack than macOS and Android give a thread.
    std::vector<Common::StackThread> threads(std::clamp(std::thread::hardware_concurrency() / 2, 1U, 8U) - 1);
    for (Common::StackThread & thread : threads) thread = Common::StackThread(Common::CompilerStackSize, [&](std::stop_token) { run(); });
    run();
    for (Common::StackThread & thread : threads) thread.join();
    if (failure) std::rethrow_exception(failure);
}
} // namespace VideoCommon::ShaderProfile
