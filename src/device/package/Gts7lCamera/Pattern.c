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

static uint32_t mix(uint32_t v) {
  v ^= v >> 16; v *= 0x85ebca6b;
  v ^= v >> 13; v *= 0xc2b2ae35;
  return v ^ v >> 16;
}

static uint32_t square_root(uint32_t v) {
  uint32_t r = 0;
  for (uint32_t bit = 1u << 15; bit; bit >>= 1) if ((r | bit) * (r | bit) <= v) r |= bit;
  return r;
}

void noise_setup(struct pattern_noise *n, uint32_t black_level, uint32_t read, uint32_t light, uint32_t seed) {
  // 四个 0 到 63 的随机数相加，接近正态分布，平均 126，标准差 36.95。后一半是前一半的相反数，平均值正好是 0，画面不会变亮或变暗
  const uint32_t half = sizeof(n->sample) / 2;
  for (uint32_t i = 0; i < half; i++) {
    const uint32_t r = mix(seed + i * 0x9e3779b9u);
    n->sample[i] = (int8_t)((int32_t)((r & 63) + (r >> 8 & 63) + (r >> 16 & 63) + (r >> 24 & 63)) - 126);
    n->sample[i + half] = (int8_t)-n->sample[i];
  }
  // 乘上 strength 再除以 1024 就是要加的值：标准差是方差的平方根，1024² / 36.95² = 768
  for (uint32_t v = 0; v < 1024; v++) n->strength[v] = (uint16_t)square_root(768 * (read + light * (v > black_level ? v - black_level : 0)));
}

void noise_add(const struct pattern_noise *n, const struct pattern_format *f, uint32_t tick, uint8_t *picture) {
  const uint32_t mask = sizeof(n->sample) - 1;
  for (uint32_t y = 0; y < f->height; y++) {
    uint8_t *p = picture + (uint64_t)y * f->row_bytes;
    uint32_t at = mix(tick * 0x9e3779b9u + y);
    for (uint32_t x = 0; x < f->width; x += 4, p += 5) {
      uint32_t low = 0;
      for (uint32_t i = 0; i < 4; i++, at++) {
        const uint32_t v = (uint32_t)p[i] << 2 | (p[4] >> 2 * i & 3);
        int32_t with = (int32_t)v + ((n->sample[at & mask] * (int32_t)n->strength[v] + 512) >> 10);
        with = with < 0 ? 0 : with > 1023 ? 1023 : with;
        p[i] = (uint8_t)(with >> 2);
        low |= (uint32_t)(with & 3) << 2 * i;
      }
      p[4] = (uint8_t)low;
    }
  }
}
