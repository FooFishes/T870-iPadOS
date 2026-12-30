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
  printf("%d 项检查，%d 项失败\n", checks, failures);
  return failures != 0;
}
