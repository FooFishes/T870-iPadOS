// timebase.patch 里换算计数器、修改 mach_absolute_time 和还原原文的部分
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "timebase.inc"

static unsigned checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("第 %d 行不成立：%s\n", __LINE__, #x); } } while (0)

enum { WORDS = 4096, PAGE = WORDS * 4 };
static uint32_t page[WORDS], before[WORDS];

static uint32_t noise = 1;
static uint32_t next(void) { return noise = noise * 1664525u + 1013904223u; }
static void fill(void) { for (unsigned i = 0; i < WORDS; i++) page[i] = next(); }
static void put(unsigned at) { memcpy(page + at, user_clock_read, sizeof user_clock_read); memcpy(before, page, sizeof page); }
static bool change(uint64_t offset, uint64_t *place, bool *added) { *place = 0; *added = false; return user_clock_change(offset, page, WORDS, place, added); }

// 和内核计算签名时一样分段；还原后的内容应当与文件里的逐字节相同
static bool same(uint64_t offset, size_t part) {
  static uint8_t whole[PAGE];
  for (size_t start = 0; start < PAGE; start += part) {
    size_t done = start, at, bytes;
    const void *original;
    while ((original = ml_user_clock_original(offset + done, (uint8_t *)page + done, start + part - done, &at, &bytes))) {
      memcpy(whole + done, (uint8_t *)page + done, at);
      memcpy(whole + done + at, original, bytes);
      done += at + bytes;
    }
    memcpy(whole + done, (uint8_t *)page + done, start + part - done);
  }
  return !memcmp(whole, before, PAGE);
}

// 用解释的办法执行改过的例程：只认得里面用到的几条指令
static uint64_t run(const uint32_t *code, uint64_t counter, uint64_t base) {
  uint64_t x0 = 0, x1 = 0, x2 = 0;
  bool equal = false;
  for (unsigned i = 0, steps = 0; steps < 50; steps++) {
    switch (code[i++]) {
      case 0xd5033fdf: break;
      case 0xf9400061: x1 = base; break;
      case 0xf9400062: x2 = base; break;
      case 0xd53be040: x0 = counter; break;
      case 0xeb02003f: equal = x1 == x2; break;
      case 0x54ffff81: if (!equal) i -= 5; break;
      case 0x8b400800: x0 += x0 >> 2; break;
      case 0x8b010000: x0 += x1; break;
      case 0xd65f03c0: return x0;
      default: return ~0ull;
    }
  }
  return ~0ull;
}

int main(void) {
  uint64_t place;
  bool added;

  // 换算：等于 floor(c * 5 / 4)，不倒退，一秒正好一秒
  uint64_t last = 0;
  for (uint64_t c = 0; c < 100000; c++) { const uint64_t t = user_clock_from_counter(c); CHECK(t == c * 5 / 4 && t >= last); last = t; }
  CHECK(user_clock_from_counter(19200000) == 24000000);
  CHECK(user_clock_from_counter(19200000ull * 86400 * 365 * 100) == 24000000ull * 86400 * 365 * 100);

  // 定时器：到点时时刻一定已经到了，早一个计数还没有到
  const uint32_t far[] = {1, 2, 3, 4, 5, 6, 7, 1000, 240000, 24000000, 0x7ffffffe, 0x7fffffff};
  for (uint64_t c = 1000; c < 1040; c++) for (unsigned i = 0; i < sizeof far / sizeof *far; i++) {
    const uint64_t now = user_clock_from_counter(c), due = now + far[i], ticks = user_clock_to_counter(far[i]);
    CHECK(user_clock_from_counter(c + ticks) >= due && ticks <= 0x7fffffff && ticks > 0);
    CHECK(ticks < 2 || user_clock_from_counter(c + ticks - 2) < due);
  }
  CHECK(user_clock_to_counter(0) == 0);

  // 没有这个例程的页不动，也不影响还原
  fill(); memcpy(before, page, sizeof page);
  CHECK(!change(0x4000, &place, &added) && !place && !memcmp(before, page, sizeof page) && same(0x4000, 4096));

  // 系统里实际的三处：文件里的位置和页内偏移
  const struct { uint64_t offset; unsigned at; } real[] = {{0x18000, 0x33e4 / 4}, {0x15f40000, 0x23e4 / 4}, {0x381a0000, 0x0cec / 4}};
  for (unsigned i = 0; i < 3; i++) {
    fill(); put(real[i].at);
    CHECK(change(real[i].offset, &place, &added) && added && place == real[i].offset + real[i].at * 4 + 24);
    CHECK(!memcmp(page, before, (real[i].at + 6) * 4) && !memcmp(page + real[i].at + 9, before + real[i].at + 9, (WORDS - real[i].at - 9) * 4));
    CHECK(run(page + real[i].at, 19200000, 77) == 24000077 && run(before + real[i].at, 19200000, 77) == 19200077);
    CHECK(same(real[i].offset, 4096) && same(real[i].offset, PAGE));
    CHECK(!change(real[i].offset, &place, &added) && !place);                      // 已经改过，不会再改一次
    memcpy(page, before, sizeof page);                                             // 页面被收回后重新读入
    CHECK(change(real[i].offset, &place, &added) && !added && same(real[i].offset, 4096));
    // 同样的内容在别的位置、或者只改了一部分，都不当成我们改的
    size_t at, bytes;
    CHECK(!ml_user_clock_original(real[i].offset + PAGE, page, PAGE, &at, &bytes));
    page[real[i].at + 7] ^= 1;
    CHECK(!ml_user_clock_original(real[i].offset, page, PAGE, &at, &bytes));
  }

  // 跨过 4 KB 的不改；少一条指令的不改
  fill(); put(1024 - 5);
  CHECK(!change(0x900000, &place, &added) && place && !memcmp(before, page, sizeof page));
  for (unsigned i = 0; i < 10; i++) { fill(); put(100); page[100 + i] ^= 0x20; memcpy(before, page, sizeof page); CHECK(!change(0x900000, &place, &added) && !place && !memcmp(before, page, sizeof page)); }
  // 页的开头和结尾
  fill(); put(0); CHECK(change(0xa00000, &place, &added) && added && same(0xa00000, 4096));
  fill(); put(WORDS - 10); CHECK(change(0xb00000, &place, &added) && added && same(0xb00000, 4096));

  // 位置只记得住八个，记不下的不改，否则以后还原不了
  for (unsigned i = 0; i < 6; i++) {
    fill(); put(500);
    const bool room = i < 3;
    CHECK(change(0xc00000 + i * PAGE, &place, &added) == room && place && added == room && (memcmp(before, page, sizeof page) != 0) == room);
    CHECK(same(0xc00000 + i * PAGE, 4096));
  }

  printf("%s：%u 项检查，%u 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
