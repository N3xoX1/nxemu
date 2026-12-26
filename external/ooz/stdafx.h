// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#define _CRT_SECURE_NO_WARNINGS 1

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include <assert.h>

#ifdef _MSC_VER
#include <intrin.h>
#if defined(_M_ARM64)
#include "ooz_neon.h"
#else
#include <emmintrin.h>
#include <smmintrin.h>
#endif
#pragma warning(disable : 4242 4244 4267 4018 4101 4996)
#else
#if defined(__aarch64__)
#include "ooz_neon.h"
#else
#include <x86intrin.h>
#endif
#define __int64 long long
#define __forceinline inline __attribute__((always_inline))
static inline unsigned char _BitScanReverse(unsigned long* index, unsigned int x) {
    *index = 31 - __builtin_clz(x);
    return x != 0;
}
static inline unsigned char _BitScanForward(unsigned long* index, unsigned int x) {
    *index = __builtin_ctz(x);
    return x != 0;
}
#define _byteswap_ushort __builtin_bswap16
#define _byteswap_ulong __builtin_bswap32
#define _byteswap_uint64 __builtin_bswap64
#ifndef _rotl
#define _rotl(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
#endif
#endif

typedef unsigned char byte;
typedef unsigned char uint8;
typedef unsigned int uint32;
typedef unsigned long long uint64;
typedef long long int64;
typedef int int32;
typedef unsigned short uint16;
typedef short int16;
typedef unsigned int uint;
