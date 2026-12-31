// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "common/polyfill_thread.h"
#include "common/stack_thread.h"
#include "common/thread.h"
#include "common/unique_function.h"

namespace Common
{

template <class StateType = void>
class StatefulThreadWorker
{
    static constexpr bool with_state = !std::is_same_v<StateType, void>;

    struct DummyCallable
    {
        int operator()() const noexcept
        {
            return 0;
        }
    };

    using Task =
        std::conditional_t<with_state, UniqueFunction<void, StateType *>, UniqueFunction<void>>;
    using StateMaker = std::conditional_t<with_state, std::function<StateType()>, DummyCallable>;

public:
    explicit StatefulThreadWorker(size_t num_workers, std::string name, StateMaker func = {},
                                  ThreadPriority priority = ThreadPriority::Normal,
                                  size_t stack_size = 0) :
        workers_queued{num_workers},
        desired_priority{priority},
        thread_name{std::move(name)}
    {
        const auto lambda = [this, func, priority](std::stop_token stop_token) {
            Common::SetCurrentThreadName(thread_name.c_str());
            ThreadPriority applied_priority = ThreadPriority::Normal;
            if (priority != ThreadPriority::Normal)
            {
                Common::SetCurrentThreadPriority(priority);
                applied_priority = priority;
            }
            {
                [[maybe_unused]] std::conditional_t<with_state, StateType, int> state{func()};
                while (!stop_token.stop_requested())
                {
                    Task task;
                    {
                        std::unique_lock lock{queue_mutex};
                        if (requests.empty())
                        {
                            wait_condition.notify_all();
                        }
                        Common::CondvarWait(condition, lock, stop_token,
                                            [this] { return !requests.empty(); });
                        if (stop_token.stop_requested())
                        {
                            break;
                        }
                        task = std::move(requests.front());
                        requests.pop_front();
                    }
                    const ThreadPriority target = desired_priority.load(std::memory_order_relaxed);
                    if (target != applied_priority)
                    {
                        Common::SetCurrentThreadPriority(target);
                        applied_priority = target;
                    }
                    if constexpr (with_state)
                    {
                        task(&state);
                    }
                    else
                    {
                        task();
                    }
                    ++work_done;
                }
            }
            ++workers_stopped;
            wait_condition.notify_all();
        };
        threads.reserve(num_workers);
        for (size_t i = 0; i < num_workers; ++i)
        {
            threads.emplace_back(stack_size, lambda);
        }
    }

    StatefulThreadWorker & operator=(const StatefulThreadWorker &) = delete;
    StatefulThreadWorker(const StatefulThreadWorker &) = delete;

    StatefulThreadWorker & operator=(StatefulThreadWorker &&) = delete;
    StatefulThreadWorker(StatefulThreadWorker &&) = delete;

    void SetPriority(ThreadPriority priority) noexcept
    {
        desired_priority.store(priority, std::memory_order_relaxed);
    }

    void QueueWork(Task work, bool high_priority = false)
    {
        {
            std::unique_lock lock{queue_mutex};
            if (high_priority)
            {
                requests.emplace_front(std::move(work));
            }
            else
            {
                requests.emplace_back(std::move(work));
            }
            ++work_scheduled;
        }
        condition.notify_one();
    }

    void WaitForRequests(std::stop_token stop_token = {})
    {
        std::stop_callback callback(stop_token, [this] {
            for (StackThread & thread : threads)
            {
                thread.request_stop();
            }
        });
        std::unique_lock lock{queue_mutex};
        wait_condition.wait(lock, [this] {
            return workers_stopped >= workers_queued || work_done >= work_scheduled;
        });
    }

private:
    std::deque<Task> requests;
    std::mutex queue_mutex;
    std::condition_variable_any condition;
    std::condition_variable wait_condition;
    std::atomic<size_t> work_scheduled{};
    std::atomic<size_t> work_done{};
    std::atomic<size_t> workers_stopped{};
    std::atomic<size_t> workers_queued{};
    std::atomic<ThreadPriority> desired_priority{ThreadPriority::Normal};
    std::string thread_name;
    std::vector<StackThread> threads;
};

using ThreadWorker = StatefulThreadWorker<>;

} // namespace Common
