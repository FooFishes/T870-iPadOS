#include "Exposure.h"

enum { TARGET = 170, TOLERANCE = 20, LATENCY = 3 };   // 线性 10 位的平均亮度，经过显示曲线约为 112；允许的偏差；生效延迟

static uint32_t limit(uint64_t v, uint32_t low, uint32_t high) { return v < low ? low : v > high ? high : (uint32_t)v; }

// 向目标走八分之一，至少走 1，否则取整会使它停在离目标不远的地方
static uint32_t toward(uint32_t now, uint64_t wanted) {
  const uint32_t to = limit(wanted, 128, 1024), step = (to > now ? to - now : now - to) / 8;
  return to == now ? now : to > now ? now + (step ? step : 1) : now - (step ? step : 1);
}

void exposure_setup(struct exposure *e, const struct camera_stream *s) {
  *e = (struct exposure){*s, 0, 32, {256, 256, 256}, 0, 0};
  e->lines = limit(s->exposure_max / 4, s->exposure_min, s->exposure_max);
}

int exposure_update(struct exposure *e, const struct develop_stats *stats) {
  if (e->wait) { e->wait--; return 0; }

  // 白平衡：假定画面平均是灰的，每次只走八分之一，避免颜色跳动。太暗或大片过曝时统计不可信
  if (stats->luma > 24 && stats->bright < 200 && stats->red && stats->blue) {
    const uint64_t red = (uint64_t)e->balance.red * stats->green / stats->red, blue = (uint64_t)e->balance.blue * stats->green / stats->blue;
    e->balance.red = toward(e->balance.red, red);
    e->balance.blue = toward(e->balance.blue, blue);
  }

  // 大片过曝时，平均值已经不反映真实亮度，直接减半
  const uint32_t luma = stats->bright > 400 && stats->luma > 2 * TARGET ? 2 * TARGET : stats->luma ? stats->luma : 1;
  if (luma + TOLERANCE > TARGET && luma < TARGET + TOLERANCE) { e->settled++; return 0; }
  // 曝光总量 = 行数 × 增益。先用行数，不够再加增益，因为增益会放大噪声。每次最多变 4 倍，走全程会来回摆，所以只走四分之三
  const uint64_t total = (uint64_t)e->lines * e->gain;
  uint64_t wanted = total * TARGET / luma;
  wanted = wanted > 4 * total ? 4 * total : wanted < total / 4 ? total / 4 : wanted;
  wanted = (total + 3 * wanted + 2) / 4;
  const uint32_t lines = limit(wanted / 32, e->limits.exposure_min, e->limits.exposure_max);
  const uint32_t gain = limit((wanted + lines / 2) / lines, 32, e->limits.gain_max);
  if (lines == e->lines && gain == e->gain) { e->settled++; return 0; }
  e->lines = lines;
  e->gain = gain;
  e->settled = 0;
  e->wait = LATENCY;
  return 1;
}
