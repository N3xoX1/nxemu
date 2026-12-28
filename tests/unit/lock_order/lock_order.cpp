// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The check of the lock order finds orders that could deadlock, from runs that did not, and says
// nothing about the orders that cannot.

#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "yuzu_video_core/lock_order.h"
#include "yuzu_video_core/recursive_mutex.h"

namespace {
std::vector<std::string> cycles;
int failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

/// Runs on its own thread: the orders of all the threads count
template <typename Func>
std::size_t CyclesOf(Func&& func) {
    cycles.clear();
    std::thread{func}.join();
    return cycles.size();
}
} // namespace

int main() {
    using namespace Common;
    LockOrder::SetReporter([](const char* cycle) { cycles.emplace_back(cycle); });

    NamedMutex a{"a"};
    NamedMutex b{"b"};
    NamedMutex c{"c"};
    Check(CyclesOf([&] { std::scoped_lock first{a}; std::scoped_lock second{b}; }) == 0, "a, b");
    Check(CyclesOf([&] { std::scoped_lock first{b}; std::scoped_lock second{c}; }) == 0, "b, c");
    Check(CyclesOf([&] { std::scoped_lock first{a}; std::scoped_lock second{c}; }) == 0, "a, c");
    Check(CyclesOf([&] { std::scoped_lock first{c}; std::scoped_lock second{a}; }) == 1,
          "c, a closes the cycle of three locks");
    Check(!cycles.empty() && cycles[0].starts_with("c -> a -> "), "the cycle is written in order");
    Check(CyclesOf([&] { std::scoped_lock first{c}; std::scoped_lock second{a}; }) == 0,
          "a cycle is reported once");

    // Both orders at once never block: LockBoth lets go of the first when the second is busy
    RecursiveMutex x{"x"};
    RecursiveMutex y{"y"};
    Check(CyclesOf([&] { ScopedLockBoth lock{x, y}; ScopedLockBoth nested{y, x}; }) == 0,
          "LockBoth in both orders");
    Check(CyclesOf([&] { std::scoped_lock first{x}; std::scoped_lock second{y}; }) == 0, "x, y");
    Check(CyclesOf([&] { std::scoped_lock first{x}; std::scoped_lock again{x}; }) == 0,
          "a lock taken again by its owner");
    Check(CyclesOf([&] { std::scoped_lock first{y}; ScopedLockBoth both{x, y}; }) == 1,
          "LockBoth under one of the two can block");

    // An order through a try_lock can't block
    NamedMutex d{"d"};
    NamedMutex e{"e"};
    Check(CyclesOf([&] { std::scoped_lock first{d}; std::scoped_lock second{e}; }) == 0, "d, e");
    Check(CyclesOf([&] {
              std::scoped_lock first{e};
              std::unique_lock second{d, std::try_to_lock};
          }) == 0,
          "a try_lock adds no order");

    // A thread that waits for the work of another, while it holds what that work needs
    int worker = 0;
    NamedMutex f{"f"};
    Check(CyclesOf([&] {
              const LockOrder::Role role{&worker, "worker"};
              std::scoped_lock lock{f};
          }) == 0,
          "the worker takes f");
    Check(CyclesOf([&] {
              std::scoped_lock lock{f};
              LockOrder::Wait(&worker, "worker");
          }) == 1,
          "a wait for the worker under f");

    if (failures == 0) {
        std::puts("PASS: lock order");
    }
    return failures == 0 ? 0 : 1;
}
