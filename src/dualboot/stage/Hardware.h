// 寄存器访问。地址都是本机的；QEMU 测试版把电源芯片的寄存器换成内存里的一段，由测试程序填写。
// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

#ifdef QEMU_TEST
// QEMU 的 0x0c000000 起不是内存，访问会出错；测试程序在 0x60000000 准备了同样布局的内容
static inline uintptr_t remap(uintptr_t address) { return address >= 0x0C000000 && address < 0x10000000 ? address - 0x0C000000 + 0x60000000 : address; }
#define UFS_HOST 0x10000000ull
#else
static inline uintptr_t remap(uintptr_t address) { return address; }
#define UFS_HOST 0x01D84000ull   // 设备树 ufshc@1d84000
#endif

#ifdef HOST_TEST   // 电脑上的测试自己模拟寄存器，见 tests/
static inline void barrier(void) { }
uint32_t read32(uintptr_t address);
void write32(uintptr_t address, uint32_t value);
#else
static inline void barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline uint32_t read32(uintptr_t address) { return *(volatile uint32_t *)remap(address); }
static inline void write32(uintptr_t address, uint32_t value) { *(volatile uint32_t *)remap(address) = value; barrier(); }
#endif
