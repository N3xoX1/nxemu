// SPDX-FileCopyrightText: 2013 Dolphin Emulator Project
// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include <stdint.h>

// Every binary supplies these: the core handles them, a module forwards them to the core,
// a test reports them itself. A binary without them does not link.
void assert_fail_impl(const char * file, uint32_t line, const char * function, const char * message);
[[noreturn]] void unreachable_impl(const char * file, uint32_t line, const char * function, const char * message);

#ifdef _MSC_VER
#define ASSERT_NO_INLINE __declspec(noinline)
#else
#define ASSERT_NO_INLINE __attribute__((noinline))
#endif

// A message with format arguments needs module_common/assert_format.h.
#define ASSERT_MSG(_a_, ...)                                                     \
    ([&, assert_function_ = __func__]() ASSERT_NO_INLINE {                       \
        if (!(_a_)) [[unlikely]]                                                 \
        {                                                                        \
            assert_fail_impl(__FILE__, __LINE__, assert_function_, __VA_ARGS__); \
        }                                                                        \
    }())

#define ASSERT(_a_) ASSERT_MSG(_a_, #_a_)

#define UNREACHABLE_MSG(...)                                         \
    do                                                               \
    {                                                                \
        unreachable_impl(__FILE__, __LINE__, __func__, __VA_ARGS__); \
    } while (0)

#define UNREACHABLE() UNREACHABLE_MSG("")

#ifdef _DEBUG
#define DEBUG_ASSERT(_a_) ASSERT(_a_)
#define DEBUG_ASSERT_MSG(_a_, ...) ASSERT_MSG(_a_, __VA_ARGS__)
#else
#define DEBUG_ASSERT(_a_) \
    do                    \
    {                     \
    } while (0)
#define DEBUG_ASSERT_MSG(_a_, ...) \
    do                             \
    {                              \
    } while (0)
#endif

#define UNIMPLEMENTED() ASSERT_MSG(false, "Unimplemented code!")
#define UNIMPLEMENTED_MSG(...) ASSERT_MSG(false, __VA_ARGS__)

#define UNIMPLEMENTED_IF(cond) ASSERT_MSG(!(cond), "Unimplemented code!")
#define UNIMPLEMENTED_IF_MSG(cond, ...) ASSERT_MSG(!(cond), __VA_ARGS__)

// If the assert is ignored, execute _b_
#define ASSERT_OR_EXECUTE(_a_, _b_) \
    do                              \
    {                               \
        ASSERT(_a_);                \
        if (!(_a_)) [[unlikely]]    \
        {                           \
            _b_                     \
        }                           \
    } while (0)

// If the assert is ignored, execute _b_
#define ASSERT_OR_EXECUTE_MSG(_a_, _b_, ...) \
    do                                       \
    {                                        \
        ASSERT_MSG(_a_, __VA_ARGS__);        \
        if (!(_a_)) [[unlikely]]             \
        {                                    \
            _b_                              \
        }                                    \
    } while (0)
