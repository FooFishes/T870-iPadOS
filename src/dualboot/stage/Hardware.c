// 计时、看门狗、缓存，以及编译器可能调用的内存函数
// SPDX-License-Identifier: MIT
#include "Hardware.h"
#include "Stage.h"

// 设备树 qcom,wdt@17c10000，寄存器来自 Linux 的 drivers/watchdog/qcom-wdt.c（kpss 布局）
#define WDT_RESET 0x17C10004
#define WDT_ENABLE 0x17C10008

static uint64_t ticks(void) {
  uint64_t value;
  __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(value));
  return value;
}

static uint64_t frequency(void) {
  uint64_t value;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(value));
  return value ? value : 19200000;
}

uint32_t milliseconds(void) { return (uint32_t)(ticks() * 1000 / frequency()); }

void delay_us(uint32_t us) {
  const uint64_t end = ticks() + frequency() * us / 1000000 + 1;
  while (ticks() < end) { }
}

// 引导器可能开着看门狗等内核接管。菜单停留期间重新计时，不改变它的设置
void watchdog_pet(void) {
  if (read32(WDT_ENABLE) & 1) write32(WDT_RESET, 1);
}

void clean_range(const void *start, size_t length) {
  const uintptr_t end = (uintptr_t)start + length;
  for (uintptr_t at = (uintptr_t)start & ~63ull; at < end; at += 64) __asm__ volatile("dc civac, %0" ::"r"(at));
  barrier();
}

void cpu_state(uint64_t *control, uint64_t *level) {
  __asm__ volatile("mrs %0, sctlr_el1; mrs %1, CurrentEL" : "=r"(*control), "=r"(*level));
}

// 逐字节访问，任何对齐都可以。只用于小块数据
void *memset(void *to, int value, size_t length) {
  volatile uint8_t *p = to;
  while (length--) *p++ = (uint8_t)value;
  return to;
}

void *memcpy(void *restrict to, const void *restrict from, size_t length) {
  volatile uint8_t *p = to;
  const uint8_t *q = from;
  while (length--) *p++ = *q++;
  return to;
}
