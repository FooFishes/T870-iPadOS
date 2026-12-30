// SPDX-License-Identifier: MIT
#include "MotionEvent.h"

enum { TYPE_VENDOR = 1, TYPE_ORIENTATION = 10, TYPE_LIGHT = 12, TYPE_ACCELEROMETER = 13, TYPE_GYROSCOPE = 20, TYPE_COMPASS = 21 };

int32_t motion_fixed(uint32_t bits, int32_t scale) {
  const int exponent = (int)(bits >> 23 & 0xFF);
  if (exponent == 0 || (exponent == 0xFF && (bits & 0x7FFFFF))) return 0;   // 零、极小的数和非数
  const bool negative = (bits >> 31) != (scale < 0);
  const uint64_t product = (uint64_t)((bits & 0x7FFFFF) | 0x800000) * (uint32_t)(scale < 0 ? -scale : scale);   // 不超过 55 位
  // 数值 = 尾数 * 2^(指数-150)，再乘 2^16 / 2^20
  const int shift = 150 + 4 - exponent;
  uint64_t magnitude;
  if (shift >= 64) magnitude = 0;
  else if (shift > 0) magnitude = (product + (1ull << (shift - 1))) >> shift;
  else magnitude = product && shift > -9 ? product << -shift : product ? UINT64_MAX : 0;
  if (magnitude > INT32_MAX) magnitude = INT32_MAX;
  return negative ? -(int32_t)magnitude : (int32_t)magnitude;
}

void motion_convert(enum motion_kind kind, const uint32_t value[3], int32_t fixed[3]) {
  // 2^20 / 9.80665，取负号：苹果报告重力的方向，SLPI 和 Android 报告支撑力的方向
  const int32_t scale = kind == MOTION_ACCELEROMETER ? -106925 : 1 << 20;
  for (int i = 0; i < 3; i++) fixed[i] = motion_fixed(value[i], scale);
}

static uint8_t *put32(uint8_t *at, uint32_t value) {
  for (int i = 0; i < 4; i++) *at++ = (uint8_t)(value >> 8 * i);
  return at;
}
static uint8_t *put64(uint8_t *at, uint64_t value) { return put32(put32(at, (uint32_t)value), (uint32_t)(value >> 32)); }

// 整条消息的开头。来源由 IOHIDEventService::dispatchEvent 填写
static uint8_t *begin(uint8_t *at, uint64_t time, uint32_t events) {
  at = put64(put64(at, time), 0);
  return put32(put32(put32(at, 0), 0), events);
}
static uint8_t *event(uint8_t *at, uint32_t size, uint32_t type, uint32_t depth) {
  return put32(put32(put32(put32(at, size), type), 0), depth);
}

size_t motion_encode_vector(enum motion_kind kind, const int32_t fixed[3], uint32_t sequence, uint64_t time, uint8_t out[MOTION_EVENT_SIZE]) {
  uint8_t *at = event(begin(out, time, 1), 0x28, kind == MOTION_ACCELEROMETER ? TYPE_ACCELEROMETER : kind == MOTION_GYROSCOPE ? TYPE_GYROSCOPE : TYPE_COMPASS, 0);
  for (int i = 0; i < 3; i++) at = put32(at, (uint32_t)fixed[i]);
  return (size_t)(put32(put32(put32(at, 0), 0), sequence) - out);
}

size_t motion_encode_light(uint32_t lux, uint64_t time, uint8_t out[MOTION_EVENT_SIZE]) {
  // 亮度之后是原始通道和颜色。这里没有颜色，全部为零
  uint8_t *at = put32(event(begin(out, time, 1), 0x50, TYPE_LIGHT, 0), lux);
  while (at < out + MOTION_EVENT_SIZE) *at++ = 0;
  return MOTION_EVENT_SIZE;
}

size_t motion_encode_facing(enum motion_facing facing, uint64_t time, uint8_t out[MOTION_EVENT_SIZE]) {
  uint8_t *at = event(begin(out, time, 2), 0x24, TYPE_ORIENTATION, 0);
  at = put32(at, facing);
  for (int i = 0; i < 3; i++) at = put32(at, 0);
  at = put32(at, 1);                           // 上面的编号是厂商用法
  // CoreMotion 只认子事件里的时间，没有它就当作过期的方向丢弃
  at = event(at, 0x1C + 8, TYPE_VENDOR, 1);
  at = put32(at, 0xFF15 | (2 << 16));            // 用法页和用法
  return (size_t)(put64(put32(put32(at, 0), 8), time) - out);
}

static int32_t size(int32_t v) { return v < 0 ? -v : v; }

// 当前样本最像哪个方向。倾斜接近 45 度时没有答案，保持原来的方向
static enum motion_facing classify(const int32_t g[3]) {
  const int32_t x = size(g[0]), y = size(g[1]), z = size(g[2]);
  const int32_t large = x > y ? x : y, small = x > y ? y : x;
  if (z > FIXED_ONE * 93 / 100 && large < FIXED_ONE * 35 / 100) return g[2] < 0 ? FACING_UP : FACING_DOWN;
  if (large < FIXED_ONE / 2 || (int64_t)large * 100 < (int64_t)small * 173) return FACING_UNKNOWN;   // 离坐标轴 30 度以内
  if (y > x) return g[1] < 0 ? FACING_PORTRAIT : FACING_UPSIDE_DOWN;
  return g[0] < 0 ? FACING_LANDSCAPE_LEFT : FACING_LANDSCAPE_RIGHT;
}

enum motion_facing motion_detect(struct motion_detector *d, const int32_t gravity[3], uint64_t time) {
  // 平滑的时间常数约 100 毫秒；样本中断过就从头开始，这期间平板可能转过，所以方向也要重新确定并报告
  const uint64_t step = time - d->last;
  const bool fresh = !d->started || step > 1000;
  for (int i = 0; i < 3; i++) d->gravity[i] = fresh ? gravity[i] : d->gravity[i] + (int32_t)(((int64_t)gravity[i] - d->gravity[i]) * (int64_t)step / (int64_t)(step + 100));
  if (fresh) d->facing = FACING_UNKNOWN;
  d->started = true;
  d->last = time;
  int64_t square = 0;
  for (int i = 0; i < 3; i++) square += (int64_t)d->gravity[i] * d->gravity[i];
  const int64_t one = (int64_t)FIXED_ONE * FIXED_ONE;
  // 正在晃动时，加速度不代表重力
  const enum motion_facing seen = square < one / 2 || square > one * 2 ? FACING_UNKNOWN : classify(d->gravity);
  if (seen != d->candidate || fresh) { d->candidate = seen; d->since = time; }
  if (seen == FACING_UNKNOWN || seen == d->facing || time - d->since < 150) return FACING_UNKNOWN;
  return d->facing = seen;
}
