#pragma once

#include <cstddef>
#include <thread>
#include <type_traits>
#include <utility>

#ifndef _WIN32
#include <memory>
#include <pthread.h>
#include <system_error>
#endif

#include "common/polyfill_thread.h"

namespace Common
{

/// Stack for threads that call a driver's shader compiler. Android gives threads about 1 MiB, and
/// Qualcomm's compiler overflows it on some shaders. Pages are only used as the stack grows.
constexpr std::size_t CompilerStackSize = 8 * 1024 * 1024;

/// A std::jthread with a chosen stack size. A size of 0 keeps the system's default, and so does Windows.
/// If the system refuses the size, the thread starts with the default one.
class StackThread
{
public:
    StackThread() noexcept = default;

    template <typename F>
        requires std::is_invocable_v<std::decay_t<F> &, std::stop_token>
    StackThread(std::size_t stack_size, F && function)
    {
#ifdef _WIN32
        (void)stack_size;
        m_thread = std::jthread(std::forward<F>(function));
#else
        using Start = StartData<std::decay_t<F>>;
        std::unique_ptr<Start> start(new Start{std::forward<F>(function), m_stop_source.get_token()});

        int result = -1;
        pthread_attr_t attributes;
        if (stack_size != 0 && pthread_attr_init(&attributes) == 0)
        {
            if (pthread_attr_setstacksize(&attributes, stack_size) == 0)
            {
                result = pthread_create(&m_thread, &attributes, &Start::Run, start.get());
            }
            pthread_attr_destroy(&attributes);
        }
        if (result != 0)
        {
            result = pthread_create(&m_thread, nullptr, &Start::Run, start.get());
        }
        if (result != 0)
        {
            throw std::system_error(result, std::generic_category());
        }
        start.release();
        m_joinable = true;
#endif
    }

    StackThread(const StackThread &) = delete;
    StackThread & operator=(const StackThread &) = delete;

#ifdef _WIN32
    StackThread(StackThread &&) noexcept = default;
    StackThread & operator=(StackThread &&) noexcept = default;

    [[nodiscard]] bool joinable() const noexcept
    {
        return m_thread.joinable();
    }

    void request_stop() noexcept
    {
        m_thread.request_stop();
    }

    void join()
    {
        m_thread.join();
    }

private:
    std::jthread m_thread;
#else
    StackThread(StackThread && other) noexcept :
        m_stop_source(std::move(other.m_stop_source)),
        m_thread(other.m_thread),
        m_joinable(std::exchange(other.m_joinable, false))
    {
    }

    StackThread & operator=(StackThread && other) noexcept
    {
        if (this != &other)
        {
            StopAndJoin();
            m_stop_source = std::move(other.m_stop_source);
            m_thread = other.m_thread;
            m_joinable = std::exchange(other.m_joinable, false);
        }
        return *this;
    }

    ~StackThread()
    {
        StopAndJoin();
    }

    [[nodiscard]] bool joinable() const noexcept
    {
        return m_joinable;
    }

    void request_stop() noexcept
    {
        m_stop_source.request_stop();
    }

    void join()
    {
        if (!m_joinable)
        {
            throw std::system_error(std::make_error_code(std::errc::invalid_argument));
        }
        pthread_join(m_thread, nullptr);
        m_joinable = false;
    }

private:
    template <typename F>
    struct StartData
    {
        F function;
        std::stop_token token;

        // Like std::thread, an exception that leaves the function terminates the program
        static void * Run(void * data) noexcept
        {
            const std::unique_ptr<StartData> start(static_cast<StartData *>(data));
            start->function(std::move(start->token));
            return nullptr;
        }
    };

    void StopAndJoin() noexcept
    {
        if (m_joinable)
        {
            request_stop();
            pthread_join(m_thread, nullptr);
            m_joinable = false;
        }
    }

    std::stop_source m_stop_source;
    pthread_t m_thread{};
    bool m_joinable = false;
#endif
};

} // namespace Common
