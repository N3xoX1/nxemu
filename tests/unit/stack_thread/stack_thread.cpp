// Threads that call a driver's shader compiler need more stack than Android's default of 1 MiB.
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <thread>
#include <utility>

#include "common/stack_thread.h"
#include "yuzu_common/thread_worker.h"

namespace
{

int failures = 0;

void Check(bool condition, const char * what)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAILED: %s\n", what);
        ++failures;
    }
}

constexpr std::size_t FrameSize = 16 * 1024;

// Touches every page of its frame, and works after the call so that it cannot become a loop
std::size_t UseStack(std::size_t frames)
{
    volatile char frame[FrameSize];
    for (std::size_t i = 0; i < FrameSize; i += 1024)
    {
        frame[i] = static_cast<char>(i + frames);
    }
    const std::size_t below = frames > 1 ? UseStack(frames - 1) : 0;
    return below + (frame[1024] == static_cast<char>(1024 + frames) ? 1 : 0);
}

// More than the default stack of every system the test runs on
constexpr std::size_t LargeStack = 32 * 1024 * 1024;
constexpr std::size_t DeepFrames = 24 * 1024 * 1024 / FrameSize;

void TestStackSize()
{
#ifndef _WIN32 // Windows keeps its default stack
    std::size_t used = 0;
    {
        Common::StackThread thread(LargeStack, [&used](std::stop_token) { used = UseStack(DeepFrames); });
        thread.join();
        Check(!thread.joinable(), "a joined thread is not joinable");
    }
    Check(used == DeepFrames, "the thread has the requested stack");

    std::atomic<std::size_t> worker_used = 0;
    Common::ThreadWorker worker(2, "stack test", {}, Common::ThreadPriority::Normal, LargeStack);
    for (int i = 0; i < 4; ++i)
    {
        worker.QueueWork([&worker_used] { worker_used += UseStack(DeepFrames); });
    }
    worker.WaitForRequests();
    Check(worker_used == DeepFrames * 4, "pool threads have the requested stack");
#endif
}

void TestStop()
{
    std::atomic<bool> stopped = false;
    {
        Common::StackThread thread(Common::CompilerStackSize, [&stopped](std::stop_token token) {
            while (!token.stop_requested())
            {
                std::this_thread::yield();
            }
            stopped = true;
        });
        Check(thread.joinable(), "a started thread is joinable");
    }
    Check(stopped, "the destructor stops and joins the thread");
}

void TestMove()
{
    std::atomic<int> stopped = 0;
    const auto wait_for_stop = [&stopped](std::stop_token token) {
        while (!token.stop_requested())
        {
            std::this_thread::yield();
        }
        ++stopped;
    };
    Common::StackThread first(0, wait_for_stop);
    Common::StackThread second(std::move(first));
    Check(!first.joinable() && second.joinable(), "a move transfers the thread");
    second = Common::StackThread(0, wait_for_stop);
    Check(stopped == 1, "a move assignment stops the old thread");
    second.request_stop();
    second.join();
    Check(stopped == 2, "the new thread stops");
}

void TestFallback()
{
#ifndef _WIN32
    bool ran = false;
    // Below the system's minimum
    Common::StackThread thread(1, [&ran](std::stop_token) { ran = true; });
    thread.join();
    Check(ran, "a refused stack size falls back to the default");
#endif
}

void TestMoveOnlyFunction()
{
    int value = 0;
    std::unique_ptr<int> source = std::make_unique<int>(7);
    Common::StackThread thread(0, [&value, source = std::move(source)](std::stop_token) { value = *source; });
    thread.join();
    Check(value == 7, "a move-only function runs");
}

} // namespace

int main()
{
    TestStackSize();
    TestStop();
    TestMove();
    TestFallback();
    TestMoveOnlyFunction();
    if (failures == 0)
    {
        std::puts("stack thread tests passed");
    }
    return failures == 0 ? 0 : 1;
}
