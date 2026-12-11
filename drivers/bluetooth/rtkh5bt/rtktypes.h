/*
 * rtktypes.h - fixed-width types shared by the kernel build and the host
 * tests, so h5.c and rtlfw.c compile unchanged in both.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#pragma once

#if defined(_KERNEL_MODE)
#include <ntddk.h>
typedef UCHAR       u8;
typedef USHORT      u16;
typedef ULONG       u32;
typedef BOOLEAN     BOOL8;
#define RTK_MEMCPY(d, s, n)     RtlCopyMemory((d), (s), (n))
#define RTK_MEMCMP(a, b, n)     (RtlCompareMemory((a), (b), (n)) != (SIZE_T)(n))
#else
#include <stdint.h>
#include <string.h>
typedef uint8_t     u8;
typedef uint16_t    u16;
typedef uint32_t    u32;
typedef uint8_t     BOOL8;
#ifndef TRUE
#define TRUE  1
#define FALSE 0
#endif
#define RTK_MEMCPY(d, s, n)     memcpy((d), (s), (n))
#define RTK_MEMCMP(a, b, n)     (memcmp((a), (b), (n)) != 0)
#endif

static __inline u16 RtkGet16(const u8 *p) { return (u16)(p[0] | (p[1] << 8)); }
static __inline u32 RtkGet32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
