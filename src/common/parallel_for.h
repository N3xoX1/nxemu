// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

namespace Common
{

// Runs work(index, context) for every index below count on several threads, each with its own context.
// Returns when all the work is done. The first exception stops the others and is thrown here.
template <typename Context, typename Work>
void ParallelFor(std::size_t count, const Work & work)
{
    std::atomic<std::size_t> next = 0;
    std::mutex mutex;
    std::exception_ptr error;
    const auto run = [&] {
        try
        {
            Context context{};
            for (std::size_t index = next++; index < count; index = next++)
            {
                work(index, context);
            }
        }
        catch (...)
        {
            next = count;
            std::scoped_lock lock{mutex};
            if (!error)
            {
                error = std::current_exception();
            }
        }
    };
    const std::size_t threads = std::min<std::size_t>(count, std::clamp(std::thread::hardware_concurrency(), 1U, 16U));
    {
        std::vector<std::jthread> helpers;
        for (std::size_t i = 1; i < threads; ++i)
        {
            try
            {
                helpers.emplace_back(run);
            }
            catch (const std::system_error &)
            {
                break; // the threads that did start do all the work
            }
        }
        run();
    }
    if (error)
    {
        std::rethrow_exception(error);
    }
}

} // namespace Common
