#include "Exposure.h"

enum { TARGET = EXPOSURE_TARGET, TOLERANCE = 20, LATENCY = 3,   // 目标；允许的偏差；生效延迟
       DARK = 12, DIGITAL = 1024 };                                      // 低于 DARK 时颜色的统计都是噪声；数字增益最多 4 倍，再大只会看到噪点

static uint32_t limit(uint64_t v, uint32_t low, uint32_t high) { return v < low ? low : v > high ? high : (uint32_t)v; }

// 向目标走八分之一，至少走 1，否则取整会使它停在离目标不远的地方
static uint32_t toward(uint32_t now, uint64_t wanted) {
  const uint32_t to = limit(wanted, 128, 1024), step = (to > now ? to - now : now - to) / 8;
  return to == now ? now : to > now ? now + (step ? step : 1) : now - (step ? step : 1);
}

// 一步不到 1/64，也就是离目标不到八分之一
static int near(uint32_t a, uint32_t b) { return 64 * (a > b ? a - b : b - a) <= a; }

void exposure_setup(struct exposure *e, const struct camera_stream *s) {
  // 传感器对绿色最敏感，红蓝一般要乘 1.5 倍左右。暗处算不出白平衡，就停在这个估计值上。合成画面（sensor 为 0）本来就是平衡的
  const uint32_t guess = s->sensor ? 400 : 256;
  *e = (struct exposure){.limits = *s, .gain = 32, .longest = s->exposure_max, .digital = 256, .balance = {guess, 256, guess}};
  e->lines = limit(s->exposure_max / 4, s->exposure_min, s->exposure_max);
}

void exposure_slowest(struct exposure *e, uint32_t rate) {
  const struct camera_stream *s = &e->limits;
  const uint32_t margin = s->frame_lines > s->exposure_max ? s->frame_lines - s->exposure_max : 0;
  e->longest = rate && rate < 30000 ? (uint32_t)(s->frame_lines * 30000ull / (rate < 15000 ? 15000 : rate)) - margin : s->exposure_max;
}

struct develop_gains exposure_gains(const struct exposure *e) {
  return (struct develop_gains){e->balance.red * e->digital / 256, e->balance.green * e->digital / 256, e->balance.blue * e->digital / 256};
}

// 曝光总量 = 行数 × 增益 × 数字增益，把它分给三者。先用行数，不够再加增益，因为增益会放大噪声；然后才降低帧率，最后用数字增益。
// 返回真表示行数或增益变了
static int split(struct exposure *e, uint64_t wanted) {
  const uint64_t analog = wanted / 256;
  uint32_t lines = limit(analog / 32, e->limits.exposure_min, e->limits.exposure_max);
  const uint32_t gain = limit((analog + lines / 2) / lines, 32, e->limits.gain_max);
  if (gain == e->limits.gain_max) lines = limit(analog / gain, lines, e->longest > lines ? e->longest : lines);
  e->digital = lines == e->longest && gain == e->limits.gain_max ? limit(wanted / ((uint64_t)lines * gain), 256, DIGITAL) : 256;
  if (lines == e->lines && gain == e->gain) { e->settled++; return 0; }
  e->lines = lines;
  e->gain = gain;
  e->settled = 0;
  e->wait = LATENCY;
  return 1;
}

int exposure_update(struct exposure *e, const struct develop_stats *stats) {
  if (e->lines > e->longest) return split(e, (uint64_t)e->lines * e->gain * e->digital);     // 帧率的要求变高了，总量不变
  if (e->wait) { e->wait--; return 0; }

  // 白平衡：假定画面平均是灰的，每次只走八分之一，避免颜色跳动。太暗或大片过曝时统计不可信
  if (stats->luma * 256 / e->digital > DARK && stats->bright < 200 && stats->red && stats->blue) {
    const uint64_t red = (uint64_t)e->balance.red * stats->green / stats->red, blue = (uint64_t)e->balance.blue * stats->green / stats->blue;
    const uint32_t before[2] = {e->balance.red, e->balance.blue};
    e->balance.red = toward(e->balance.red, red);
    e->balance.blue = toward(e->balance.blue, blue);
    e->balanced = near(before[0], e->balance.red) && near(before[1], e->balance.blue);
  } else e->balanced = 1;                          // 沿用现在的值，不会再变

  // 大片过曝时，平均值已经不反映真实亮度，直接减半
  const uint32_t luma = stats->bright > 400 && stats->luma > 2 * TARGET ? 2 * TARGET : stats->luma ? stats->luma : 1;
  if (luma + TOLERANCE > TARGET && luma < TARGET + TOLERANCE) { e->settled++; return 0; }
  // 每次最多变 4 倍，走全程会来回摆，所以只走四分之三
  const uint64_t total = (uint64_t)e->lines * e->gain * e->digital;
  uint64_t wanted = total * TARGET / luma;
  wanted = wanted > 4 * total ? 4 * total : wanted < total / 4 ? total / 4 : wanted;
  wanted = (total + 3 * wanted + 2) / 4;
  return split(e, wanted);
}
