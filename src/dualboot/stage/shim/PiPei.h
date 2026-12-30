// 让 src/uefi 的 ResetMark.c 和 BootInputs.h 不带 EDK2 也能编译。只有它们用到的几个名字
// SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef uint8_t UINT8;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef uintptr_t UINTN;
typedef bool BOOLEAN;
#define VOID void
#define STATIC static
#define IN
#define OUT
#define TRUE true
#define FALSE false
#define MAX_UINT32 UINT32_MAX
#define BIT0 1u
#define BIT7 0x80u
