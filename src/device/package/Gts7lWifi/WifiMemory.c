#include "WifiMemory.h"

// 从 from 到 to 找第一个占用情况等于 wanted 的单元，没有时返回 to。整个 64 位一起看
static uint32_t next(const struct wifi_window *w, uint32_t from, uint32_t to, int wanted) {
  while (from < to) {
    const uint64_t word = (wanted ? w->taken[from / 64] : ~w->taken[from / 64]) >> from % 64;
    if (word) { from += (uint32_t)__builtin_ctzll(word); return from < to ? from : to; }
    from += 64 - from % 64;
  }
  return to;
}

static void mark(struct wifi_window *w, uint32_t at, uint32_t count, int used) {
  while (count) {
    const uint32_t bit = at % 64, bits = count < 64 - bit ? count : 64 - bit;
    const uint64_t mask = (bits == 64 ? ~0ull : (1ull << bits) - 1) << bit;
    if (used) w->taken[at / 64] |= mask; else w->taken[at / 64] &= ~mask;
    at += bits; count -= bits;
  }
}

int64_t wifi_window_take(struct wifi_window *w, uint64_t bytes) {
  if (!bytes || bytes > (uint64_t)w->units * WIFI_UNIT) return -1;
  const uint32_t count = (uint32_t)((bytes + WIFI_UNIT - 1) / WIFI_UNIT);
  uint32_t align = 1;
  while (align < count && align < WIFI_ALIGN_MOST / WIFI_UNIT) align *= 2;
  // 从上次的位置往后找，到头再从开头找一遍。无论跳过了什么，每个候选位置都重新对齐
  for (int pass = 0; pass < 2; pass++) {
    uint32_t at = pass ? 0 : w->next;
    while (at = (next(w, at, w->units, 0) + align - 1) / align * align, at < w->units && count <= w->units - at) {
      const uint32_t end = next(w, at, at + count, 1);
      if (end < at + count) { at = end; continue; }
      mark(w, at, count, 1);
      w->lengths[at] = count;
      w->next = at + count;
      w->used += count;
      if (w->used > w->most) w->most = w->used;
      return at;
    }
  }
  return -1;
}

int wifi_window_give(struct wifi_window *w, const void *address) {
  const uint64_t offset = (uint64_t)((const uint8_t *)address - w->base), unit = offset / WIFI_UNIT;
  if ((const uint8_t *)address < w->base || unit >= w->units || offset % WIFI_UNIT || !w->lengths[unit]) return 0;
  const uint32_t count = w->lengths[unit];
  mark(w, (uint32_t)unit, count, 0);
  w->lengths[unit] = 0;
  w->used -= count;
  return 1;
}

uint64_t wifi_window_bus(const struct wifi_window *w, const void *address, uint64_t bytes) {
  const uint64_t size = (uint64_t)w->units * WIFI_UNIT, offset = (uint64_t)((const uint8_t *)address - w->base);
  return (const uint8_t *)address < w->base || offset > size || bytes > size - offset ? 0 : w->bus + offset;
}
