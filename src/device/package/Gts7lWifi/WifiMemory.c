#include "WifiMemory.h"

static int taken(const struct wifi_window *w, uint32_t unit) { return w->taken[unit / 64] >> unit % 64 & 1; }

int64_t wifi_window_take(struct wifi_window *w, uint64_t bytes) {
  const uint64_t count = (bytes + WIFI_UNIT - 1) / WIFI_UNIT;
  uint32_t align = 1;
  if (!count || count > w->units) return -1;
  while (align < count && align < WIFI_ALIGN_MOST / WIFI_UNIT) align *= 2;
  // 从上次的位置往后找，到头再从开头找一遍
  for (int pass = 0; pass < 2; pass++) {
    uint32_t at = pass ? 0 : (w->next + align - 1) / align * align;
    while (at + count <= w->units) {
      if (at % 64 == 0 && w->taken[at / 64] == ~0ull) { at += 64; continue; }
      uint32_t n = 0;
      while (n < count && !taken(w, at + n)) n++;
      if (n < count) { at = (at + n + 1 + align - 1) / align * align; continue; }
      for (n = 0; n < count; n++) w->taken[(at + n) / 64] |= 1ull << (at + n) % 64;
      w->lengths[at] = (uint32_t)count;
      w->next = at + (uint32_t)count;
      w->used += (uint32_t)count;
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
  for (uint32_t n = 0; n < count; n++) w->taken[(unit + n) / 64] &= ~(1ull << (unit + n) % 64);
  w->lengths[unit] = 0;
  w->used -= count;
  return 1;
}

uint64_t wifi_window_bus(const struct wifi_window *w, const void *address, uint64_t bytes) {
  const uint64_t size = (uint64_t)w->units * WIFI_UNIT, offset = (uint64_t)((const uint8_t *)address - w->base);
  return (const uint8_t *)address < w->base || offset > size || bytes > size - offset ? 0 : w->bus + offset;
}
