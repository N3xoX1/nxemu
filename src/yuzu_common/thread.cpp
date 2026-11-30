// SPDX-FileCopyrightText: 2013 Dolphin Emulator Project
// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string>

#include "yuzu_common/error.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_common/thread.h"
#ifdef __APPLE__
#include <mach/mach.h>
#include <pthread/qos.h>
#elif defined(_WIN32)
#include <windows.h>
#include "yuzu_common/string_util.h"
#else
#if defined(__Bitrig__) || defined(__DragonFly__) || defined(__FreeBSD__) || defined(__OpenBSD__)
#include <pthread_np.h>
#else
#include <pthread.h>
#endif
#include <sched.h>
#ifdef __linux__
#include <sys/resource.h>
#endif
#endif
#ifndef _WIN32
#include <unistd.h>
#endif

#ifdef __FreeBSD__
#define cpu_set_t cpuset_t
#endif

namespace Common {

#ifdef _WIN32

void SetCurrentThreadPriority(ThreadPriority new_priority) {
    auto handle = GetCurrentThread();
    int windows_priority = 0;
    switch (new_priority) {
    case ThreadPriority::Low:
        windows_priority = THREAD_PRIORITY_BELOW_NORMAL;
        break;
    case ThreadPriority::Normal:
        windows_priority = THREAD_PRIORITY_NORMAL;
        break;
    case ThreadPriority::High:
        windows_priority = THREAD_PRIORITY_ABOVE_NORMAL;
        break;
    case ThreadPriority::VeryHigh:
        windows_priority = THREAD_PRIORITY_HIGHEST;
        break;
    case ThreadPriority::Critical:
        windows_priority = THREAD_PRIORITY_TIME_CRITICAL;
        break;
    default:
        windows_priority = THREAD_PRIORITY_NORMAL;
        break;
    }
    SetThreadPriority(handle, windows_priority);
}

#elif defined(__APPLE__)

void SetCurrentThreadPriority(ThreadPriority new_priority) {
    qos_class_t qos_class = QOS_CLASS_DEFAULT;
    switch (new_priority) {
    case ThreadPriority::Low:
        qos_class = QOS_CLASS_UTILITY;
        break;
    case ThreadPriority::Normal:
        qos_class = QOS_CLASS_DEFAULT;
        break;
    case ThreadPriority::High:
        qos_class = QOS_CLASS_USER_INITIATED;
        break;
    case ThreadPriority::VeryHigh:
    case ThreadPriority::Critical:
        qos_class = QOS_CLASS_USER_INTERACTIVE;
        break;
    }

    if (const int result = pthread_set_qos_class_self_np(qos_class, 0); result != 0) {
        LOG_ERROR(Common, "Failed to set thread QoS class: {}", result);
    }
}

#elif defined(__linux__)

void SetCurrentThreadPriority(ThreadPriority new_priority) {
    // Under Linux/Android SCHED_OTHER, pthread_setschedparam has min==max==0 (a no-op).
    // On Linux (NPTL), setpriority(PRIO_PROCESS, 0, nice) adjusts only the calling thread's
    // nice value; lowering priority (nice > 0) always works unprivileged, and raising fails
    // harmlessly when CAP_SYS_NICE / RLIMIT_NICE does not permit it.
    int nice_value = 0;
    switch (new_priority) {
    case ThreadPriority::Low:
        nice_value = 10;
        break;
    case ThreadPriority::Normal:
        nice_value = 0;
        break;
    case ThreadPriority::High:
        nice_value = -4;
        break;
    case ThreadPriority::VeryHigh:
        nice_value = -8;
        break;
    case ThreadPriority::Critical:
        nice_value = -12;
        break;
    }
    setpriority(PRIO_PROCESS, 0, nice_value);
}

#else

void SetCurrentThreadPriority(ThreadPriority new_priority) {
    pthread_t this_thread = pthread_self();

    const auto scheduling_type = SCHED_OTHER;
    s32 max_prio = sched_get_priority_max(scheduling_type);
    s32 min_prio = sched_get_priority_min(scheduling_type);
    u32 level = std::max(static_cast<u32>(new_priority) + 1, 4U);

    struct sched_param params;
    if (max_prio > min_prio) {
        params.sched_priority = min_prio + ((max_prio - min_prio) * level) / 4;
    } else {
        params.sched_priority = min_prio - ((min_prio - max_prio) * level) / 4;
    }

    pthread_setschedparam(this_thread, scheduling_type, &params);
}

#endif

#ifdef _MSC_VER

// Sets the debugger-visible name of the current thread.
void SetCurrentThreadName(const char* name) {
    SetThreadDescription(GetCurrentThread(), UTF8ToUTF16W(name).data());
}

#else // !MSVC_VER, so must be POSIX threads

// MinGW with the POSIX threading model does not support pthread_setname_np
#if !defined(_WIN32) || defined(_MSC_VER)
void SetCurrentThreadName(const char* name) {
#ifdef __APPLE__
    pthread_setname_np(name);
#elif defined(__Bitrig__) || defined(__DragonFly__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    pthread_set_name_np(pthread_self(), name);
#elif defined(__NetBSD__)
    pthread_setname_np(pthread_self(), "%s", (void*)name);
#elif defined(__linux__)
    // Linux limits thread names to 15 characters and will outright reject any
    // attempt to set a longer name with ERANGE.
    std::string truncated(name, std::min(strlen(name), static_cast<size_t>(15)));
    if (int e = pthread_setname_np(pthread_self(), truncated.c_str())) {
        errno = e;
        LOG_ERROR(Common, "Failed to set thread name to '{}': {}", truncated, GetLastErrorMsg());
    }
#else
    pthread_setname_np(pthread_self(), name);
#endif
}
#endif

#if defined(_WIN32)
void SetCurrentThreadName(const char* name) {
    // Do Nothing on MingW
}
#endif

#endif

} // namespace Common
