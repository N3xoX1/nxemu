// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>

namespace VideoCommon::ShaderProfile
{
// Runs work(0) to work(count - 1) on several threads; the first error stops the rest and is thrown.
void Parallel(size_t count, const std::function<void(size_t)> & work);

// Bytes the threads share. One that needs more than there are at all runs alone. A thread must not
// ask for more while it holds some.
class ByteBudget
{
public:
    explicit ByteBudget(uint64_t limit_) :
        limit(limit_), left(limit_)
    {
    }
    class Hold
    {
    public:
        Hold(ByteBudget & budget_, uint64_t bytes_) :
            budget(budget_), bytes(std::min(bytes_, budget_.limit))
        {
            std::unique_lock lock{budget.mutex};
            budget.freed.wait(lock, [this] { return bytes <= budget.left; });
            budget.left -= bytes;
        }
        ~Hold()
        {
            {
                const std::scoped_lock lock{budget.mutex};
                budget.left += bytes;
            }
            budget.freed.notify_all();
        }
        Hold(const Hold &) = delete;
        Hold & operator=(const Hold &) = delete;

    private:
        ByteBudget & budget;
        const uint64_t bytes;
    };

private:
    const uint64_t limit;
    uint64_t left;
    std::mutex mutex;
    std::condition_variable freed;
};
} // namespace VideoCommon::ShaderProfile
