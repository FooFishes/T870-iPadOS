// 日志。写在内核 ramoops 区的第一段，内核把它当作一次转储，重启后导出为 dmesg-ramoops-0；
// 控制台那一段（0x9FA40000）留给 UEFI 和 iPadOS 内核。
// SPDX-License-Identifier: MIT
#include <stdarg.h>
#include "Hardware.h"
#include "Stage.h"

#define LOG_BASE 0x9FA00000ull          // 设备树 ramoops@9FA00000，record-size 是 0x40000
#define LOG_SIZE 0x2000u                // 用不到更多
#define LOG_SIGNATURE 0x43474244u       // Linux fs/pstore/ram_core.c 的 "DBGC"

static uint32_t used;

static void put(char c) {
  if (used >= LOG_SIZE) return;
  *(volatile char *)(LOG_BASE + 12 + used++) = c;
}

static void put_text(const char *text) { while (*text) put(*text++); }

static void put_number(uint64_t value, unsigned base) {
  char digits[20];
  int n = 0;
  do { digits[n++] = "0123456789abcdef"[value % base]; value /= base; } while (value);
  while (n) put(digits[--n]);
}

void log_start(void) {
  used = 0;
  // 没有这一行，内核不认为它是有效的转储（fs/pstore/ram.c 的 ramoops_read_kmsg_hdr）
  put_text("====1.000000-D\n");
}

// 只支持 %s、%u、%x、%lx
void log_print(const char *format, ...) {
  va_list list;
  va_start(list, format);
  put_text("dualboot ");
  put_number(milliseconds(), 10);
  put_text(" ms: ");
  for (const char *p = format; *p; p++) {
    if (*p != '%') { put(*p); continue; }
    const bool wide = p[1] == 'l';
    p += wide ? 2 : 1;
    if (*p == 's') put_text(va_arg(list, const char *));
    else put_number(wide ? va_arg(list, unsigned long) : va_arg(list, unsigned), *p == 'x' ? 16 : 10);
  }
  va_end(list);
  // 每写一条就更新头部，随时重启都能留下前面的内容
  write32(LOG_BASE + 4, used);
  write32(LOG_BASE + 8, used);
  write32(LOG_BASE, LOG_SIGNATURE);
}
