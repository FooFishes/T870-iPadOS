#include "Pattern.h"

const uint16_t pattern_colours[PATTERN_BARS][3] = {
  {700, 700, 700}, {700, 700, 60}, {60, 700, 700}, {60, 700, 60}, {700, 60, 700}, {700, 60, 60}, {60, 60, 700}, {180, 180, 180},
};

void pattern_square(const struct pattern_format *f, uint32_t tick, uint32_t *x, uint32_t *y, uint32_t *side) {
  *side = (f->height / 8) & ~3u;
  const uint32_t range = f->width - *side, step = tick * 16 % (2 * range);
  *x = (step < range ? step : 2 * range - step) & ~3u;
  *y = (f->height * 3 / 8) & ~1u;
}

void pattern_draw(const struct pattern_format *f, uint32_t tick, uint32_t brightness, uint8_t *out) {
  uint32_t sx, sy, side;
  pattern_square(f, tick, &sx, &sy, &side);
  const uint32_t ramp = f->height * 3 / 4, room = 1023 - f->black_level;
  // 每行只有三种内容（彩条、渐变、带方块的彩条），每种又分奇偶行，所以先算出一行再复制，模拟器里也够快
  uint32_t done[6] = {0};       // 存放位置加一，0 表示还没有
  for (uint32_t y = 0; y < f->height; y++) {
    uint8_t *row = out + (uint64_t)y * f->row_bytes;
    const uint32_t kind = y >= ramp ? 1 : y >= sy && y < sy + side ? 2 : 0, slot = 2 * kind + (y & 1);
    if (done[slot]) {
      const uint8_t *from = out + (uint64_t)(done[slot] - 1) * f->row_bytes;
      for (uint32_t i = 0; i < f->width / 4 * 5; i++) row[i] = from[i];
      continue;
    }
    done[slot] = y + 1;
    for (uint32_t x = 0; x < f->width; x += 4) {
      uint32_t low = 0;
      for (uint32_t i = 0; i < 4; i++) {
        const uint32_t px = x + i, column = (px ^ f->bayer) & 1, line = (y ^ f->bayer >> 1) & 1;
        const uint32_t colour = column + line;      // 0 红，1 绿，2 蓝
        uint32_t v = kind == 1 ? px * 1000 / f->width : kind == 2 && px >= sx && px < sx + side ? 1000 : pattern_colours[px * PATTERN_BARS / f->width][colour];
        v = v * room / 1000 * brightness >> 8;
        v = (v > room ? room : v) + f->black_level;
        row[x / 4 * 5 + i] = (uint8_t)(v >> 2);
        low |= (v & 3) << 2 * i;
      }
      row[x / 4 * 5 + 4] = (uint8_t)low;
    }
  }
}
