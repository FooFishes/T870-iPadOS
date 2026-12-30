// 复制大块数据。缓存关闭时每次访问都直接到内存，所以一次复制 16 字节
// SPDX-License-Identifier: MIT
#include "Stage.h"

static inline void copy_16(uint64_t to, uint64_t from) {
#ifdef __aarch64__
  __asm__ volatile("ldp x9, x10, [%0]; stp x9, x10, [%1]" ::"r"(from), "r"(to) : "x9", "x10", "memory");
#else   // 电脑上的测试
  for (int i = 0; i < 2; i++) ((volatile uint64_t *)to)[i] = ((const volatile uint64_t *)from)[i];
#endif
}

void copy_exact(uint64_t to, uint64_t from, uint64_t length) {
  const uint64_t end = to + length;
  for (; end - to >= 16; to += 16, from += 16) copy_16(to, from);
  for (; to < end; to++, from++) *(volatile uint8_t *)to = *(const volatile uint8_t *)from;
}
