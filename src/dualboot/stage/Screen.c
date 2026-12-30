// 在引导器点亮的画面上写字。字形是 EDK2 的 8×19 点阵，编译时由 build.py 取出，放大 4 倍。
// SPDX-License-Identifier: MIT
#include <stdint.h>
#include "Font.h"   // 编译时生成
#include "Stage.h"

#define SCREEN 0x9C000000ull   // 设备树 cont_splash_region，每个像素 4 字节
enum { WIDTH = 1600, HEIGHT = 2560, SCALE = 4, LINE = FONT_HEIGHT * SCALE + 24, TOP = 760, COLUMNS = 30 };

// 缓存关闭时每次写入都直接到内存，所以一次写两个像素
static void fill(unsigned x, unsigned y, unsigned width, unsigned height, uint32_t color) {
  const uint64_t pair = (uint64_t)color << 32 | color;
  for (unsigned row = y; row < y + height; row++) {
    volatile uint64_t *p = (volatile uint64_t *)(SCREEN + ((uint64_t)row * WIDTH + x) * 4);
    for (unsigned i = 0; i < width / 2; i++) p[i] = pair;
  }
}

void screen_clear(void) { fill(0, 0, WIDTH, HEIGHT, 0xFF000000); }

// 居中写一行，不足的部分填背景。selected 时反白
void screen_line(unsigned row, const char *text, bool selected) {
  const uint32_t back = selected ? 0xFFFFFFFF : 0xFF000000, ink = selected ? 0xFF000000 : 0xFFE0E0E0;
  const unsigned y = TOP + row * LINE, left = (WIDTH - COLUMNS * FONT_WIDTH * SCALE) / 2;
  unsigned length = 0;
  while (text[length] && length < COLUMNS) length++;
  fill(left, y, COLUMNS * FONT_WIDTH * SCALE, LINE - 8, back);
  const unsigned start = left + (COLUMNS - length) / 2 * FONT_WIDTH * SCALE;
  for (unsigned i = 0; i < length; i++) {
    const unsigned c = (uint8_t)text[i];
    if (c <= FONT_FIRST || c > FONT_LAST) continue;
    for (unsigned line = 0; line < FONT_HEIGHT; line++) {
      const uint8_t bits = font[c - FONT_FIRST][line];
      for (unsigned dot = 0; dot < FONT_WIDTH; dot++)
        if (bits & (0x80u >> dot)) fill(start + (i * FONT_WIDTH + dot) * SCALE, y + 8 + line * SCALE, SCALE, SCALE, ink);
    }
  }
}
