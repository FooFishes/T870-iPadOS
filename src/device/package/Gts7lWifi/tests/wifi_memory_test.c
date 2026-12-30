// 编译：gcc -Wall -Wextra -Werror -fsanitize=address,undefined -I.. wifi_memory_test.c ../WifiMemory.c
#include "WifiMemory.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("%d: %s\n", __LINE__, #x); } } while (0)

enum { units = 256 };
static uint8_t memory[units * WIFI_UNIT];
static uint64_t map[units / 64];
static uint32_t lengths[units];

// 和驱动相同的 96 MiB，最后一页留给中断消息。只算地址，不读写内容
enum { wholeUnits = ((96 << 20) - 4096) / WIFI_UNIT };
static uint64_t wholeMap[(96 << 20) / WIFI_UNIT / 64];
static uint32_t wholeLengths[wholeUnits];
static struct wifi_window whole(uint8_t *base) {
  memset(wholeMap, 0, sizeof(wholeMap)); memset(wholeLengths, 0, sizeof(wholeLengths));
  return (struct wifi_window){base, 0xa0000000, wholeUnits, 0, 0, 0, wholeMap, wholeLengths};
}
static uint64_t alignment(uint64_t bytes) {
  uint64_t align = WIFI_UNIT;
  while (align < bytes && align < WIFI_ALIGN_MOST) align *= 2;
  return align;
}

// 前面留着一小段，反复申请并归还同样大小的一段。绕回开头时要跳过整组已占用的单元，之后仍要对齐
static void large(uint8_t *base) {
  for (uint64_t kept = 64 << 10; kept <= 1 << 20; kept *= 2)
    for (uint64_t bytes = 128 << 10; bytes <= 8 << 20; bytes *= 2)
      for (int uneven = 0; uneven < 2; uneven++) {
        struct wifi_window w = whole(base);
        const uint64_t size = uneven ? bytes - 5000 : bytes;
        int64_t first = wifi_window_take(&w, kept), wrong = 0, missing = 0, wraps = 0, before = -1;
        for (int i = 0; i < 2000; i++) {
          const int64_t unit = wifi_window_take(&w, size);
          if (unit < 0) { missing++; continue; }
          wrong += (uint64_t)unit * WIFI_UNIT % alignment(size) != 0;
          wraps += unit <= before;
          before = unit;
          CHECK(wifi_window_bus(&w, base + unit * WIFI_UNIT, size) == 0xa0000000 + (uint64_t)unit * WIFI_UNIT);
          CHECK(wifi_window_give(&w, base + unit * WIFI_UNIT));
        }
        CHECK(first == 0 && !wrong && !missing && wraps > 1);
        CHECK(w.used == kept / WIFI_UNIT && w.most <= (kept + size + WIFI_UNIT - 1) / WIFI_UNIT);
      }
}

// 占满到只剩一个合适的位置：无论从哪里开始找都要找到它，多一字节就没有
static void last_place(uint8_t *base) {
  struct wifi_window w = whole(base);
  const uint32_t place = 40 << 10, count = 1 << 10;
  memset(wholeMap, 0xff, sizeof(wholeMap));
  for (uint32_t unit = place - 3; unit < place + count; unit++) wholeMap[unit / 64] &= ~(1ull << unit % 64);
  for (uint32_t from = 0; from < wholeUnits; from += 997) {
    w.next = from;
    CHECK(wifi_window_take(&w, 1 << 20) == place && wifi_window_take(&w, 1 << 20) == -1);
    CHECK(wifi_window_give(&w, base + ((uint64_t)place << 10)));
    CHECK(wifi_window_take(&w, (1 << 20) + 1) == -1);
  }
}

int main(void) {
  struct wifi_window w = {memory, 0xa0000000, units, 0, 0, 0, map, lengths};
  CHECK(wifi_window_take(&w, 0) == -1 && wifi_window_take(&w, sizeof(memory) + 1) == -1);
  CHECK(wifi_window_take(&w, 100) == 0 && wifi_window_take(&w, 2048) == 2 && wifi_window_take(&w, 5000) == 8 && w.used == 8);
  CHECK(wifi_window_bus(&w, memory + 8192, 5000) == 0xa0002000 && !wifi_window_bus(&w, memory + sizeof(memory) - 1, 2));
  CHECK(!wifi_window_give(&w, memory + 9 * WIFI_UNIT) && !wifi_window_give(&w, memory + 8 * WIFI_UNIT + 1) && !wifi_window_give(&w, memory + sizeof(memory)));
  CHECK(wifi_window_give(&w, memory + 8 * WIFI_UNIT) && !wifi_window_give(&w, memory + 8 * WIFI_UNIT) && w.used == 3);
  CHECK(wifi_window_give(&w, memory) && wifi_window_give(&w, memory + 2 * WIFI_UNIT) && !w.used && !map[0]);
  w.next = 0;
  CHECK(wifi_window_take(&w, sizeof(memory)) == 0 && wifi_window_take(&w, 1) == -1 && w.most == units && wifi_window_give(&w, memory));

  // 随机申请和归还：每段内容不同，不能互相覆盖
  struct { uint8_t *at; uint32_t size; uint8_t mark; } held[64] = {{0}};
  srand(1);
  for (int i = 0; i < 200000; i++) {
    const int n = rand() % 64;
    if (held[n].at) {
      if (held[n].at[0] != held[n].mark || held[n].at[held[n].size - 1] != held[n].mark) { CHECK(!"内容被覆盖"); break; }
      if (!wifi_window_give(&w, held[n].at)) { CHECK(!"不能归还"); break; }
      held[n].at = NULL;
      continue;
    }
    const uint32_t size = (uint32_t)(rand() % 9000 + 1);
    const int64_t unit = wifi_window_take(&w, size);
    if (unit < 0) continue;
    held[n].at = memory + unit * WIFI_UNIT; held[n].size = size; held[n].mark = (uint8_t)i;
    uint32_t align = WIFI_UNIT;
    while (align < size) align *= 2;
    if (unit * WIFI_UNIT % align) { CHECK(!"没有对齐"); break; }
    memset(held[n].at, held[n].mark, size);
  }
  for (int n = 0; n < 64; n++) if (held[n].at) wifi_window_give(&w, held[n].at);
  CHECK(!w.used && !map[0] && !map[1] && !map[2] && !map[3]);
  uint8_t *base = malloc(96 << 20);                                  // 只用它的地址
  large(base);
  last_place(base);
  free(base);
  printf("%d 项检查，%d 项失败\n", checks, failures);
  return failures != 0;
}
