// 在电脑上运行：gcc -std=gnu11 -Wall -Wextra -fsanitize=address,undefined tests/motion_event_test.c MotionEvent.c -lm
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../MotionEvent.h"

static uint32_t bits(float v) { uint32_t b; memcpy(&b, &v, 4); return b; }
static uint32_t word(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static void conversion(void) {
  const float values[] = {0, 1, -1, 0.5f, 9.80665f, -9.80665f, 1e-7f, 3.14159f, 48.2f, -156.9f, 32000, 1e-40f};
  for (unsigned i = 0; i < sizeof(values) / sizeof(*values); i++) {
    int32_t got = motion_fixed(bits(values[i]), 1 << 20);
    assert(fabs(got - values[i] * 65536.0) <= 1 + fabs(values[i]) * 0.01);
  }
  assert(motion_fixed(bits(1e9f), 1 << 20) == INT32_MAX && motion_fixed(bits(-1e30f), 1 << 20) == -INT32_MAX);
  assert(motion_fixed(bits(INFINITY), 1 << 20) == INT32_MAX && motion_fixed(bits(NAN), 1 << 20) == 0);
  for (int e = 1; e < 255; e++) motion_fixed((uint32_t)e << 23 | 0x7FFFFF, -(1 << 20));   // 位移不越界
  int32_t g[3];
  motion_convert(MOTION_ACCELEROMETER, (uint32_t[]){bits(0), bits(9.80665f), bits(-9.80665f)}, g);
  assert(g[0] == 0 && abs(g[1] + 65536) < 4 && abs(g[2] - 65536) < 4);
}

static void encoding(void) {
  uint8_t out[MOTION_EVENT_SIZE];
  size_t n = motion_encode_facing(FACING_LANDSCAPE_LEFT, 0x1122334455667788ull, out);
  assert(n == 28 + 0x24 + 0x24 && n <= sizeof(out));
  assert(word(out) == 0x55667788 && word(out + 24) == 2);
  assert(word(out + 28) == 0x24 && word(out + 32) == 10 && word(out + 28 + 16) == 0x67 && word(out + 28 + 32) == 1);
  const uint8_t *child = out + 28 + 0x24;
  assert(word(child) == 0x24 && word(child + 4) == 1 && word(child + 16) == 0x0002FF15 && word(child + 24) == 8);
  assert(word(child + 28) == 0x55667788 && word(child + 32) == 0x11223344);
  n = motion_encode_vector(MOTION_GYROSCOPE, (int32_t[]){1, -2, 3}, 9, 5, out);
  assert(n == 28 + 0x28 && word(out + 24) == 1 && word(out + 32) == 20 && word(out + 48) == 0xFFFFFFFE && word(out + 28 + 0x24) == 9);
}

static void light(void) {
  uint8_t out[MOTION_EVENT_SIZE];
  memset(out, 0xAA, sizeof(out));
  assert(motion_encode_light(1234, 7, out) == 28 + 0x50 && word(out + 28) == 0x50 && word(out + 32) == 12 && word(out + 44) == 1234);
  for (size_t i = 48; i < sizeof(out); i++) assert(out[i] == 0);
}

static uint64_t now = 5000;
// 以 20 毫秒的间隔保持一个姿势，返回这段时间里报告的最后一个方向和次数
static enum motion_facing hold(struct motion_detector *d, double x, double y, double z, int ms, int *changes) {
  enum motion_facing last = FACING_UNKNOWN;
  for (int t = 0; t < ms; t += 20, now += 20) {
    enum motion_facing f = motion_detect(d, (int32_t[]){(int32_t)(x * 65536), (int32_t)(y * 65536), (int32_t)(z * 65536)}, now);
    if (f) { last = f; if (changes) ++*changes; }
  }
  return last;
}
static enum motion_facing roll(struct motion_detector *d, double degrees, int ms, int *changes) {
  const double r = degrees * M_PI / 180;
  return hold(d, -sin(r) * 0.8, -cos(r) * 0.8, -0.6, ms, changes);   // 屏幕略微后仰
}

static void detection(void) {
  struct motion_detector d = {0};
  int changes = 0;
  assert(roll(&d, 0, 1000, &changes) == FACING_PORTRAIT && changes == 1);
  assert(roll(&d, 90, 1000, &changes) == FACING_LANDSCAPE_LEFT);
  assert(roll(&d, 180, 1000, &changes) == FACING_UPSIDE_DOWN);
  assert(roll(&d, 270, 1000, &changes) == FACING_LANDSCAPE_RIGHT);
  assert(roll(&d, 0, 1000, &changes) == FACING_PORTRAIT && changes == 5);
  // 在 45 度附近来回晃动不会改变方向
  changes = 0;
  for (int i = 0; i < 40; i++) roll(&d, i & 1 ? 35 : 55, 200, &changes);
  assert(changes == 0 && d.facing == FACING_PORTRAIT);
  // 转到 70 度才算横屏
  assert(roll(&d, 70, 1000, &changes) == FACING_LANDSCAPE_LEFT && changes == 1);
  // 平放是另一种方向，慢慢拿起来之后恢复
  assert(hold(&d, 0, 0, -1, 1000, &changes) == FACING_UP);
  assert(hold(&d, 0, -0.3, -0.95, 1000, &changes) == FACING_UNKNOWN);
  assert(roll(&d, 90, 1000, &changes) == FACING_LANDSCAPE_LEFT);
  assert(hold(&d, 0, 0, 1, 1000, &changes) == FACING_DOWN);
  // 用力晃动和自由落体时没有结论
  changes = 0;
  hold(&d, 0, -2.5, 0, 1000, &changes);
  hold(&d, 0, 0, 0, 1000, &changes);
  assert(changes == 0);
  // 短暂的干扰不算
  roll(&d, 0, 1000, NULL);
  assert(d.facing == FACING_PORTRAIT);
  changes = 0;
  roll(&d, 90, 100, &changes);
  roll(&d, 0, 1000, &changes);
  assert(changes == 0);
  // 样本中断很久之后重新开始
  now += 60000;
  assert(roll(&d, 180, 400, &changes) == FACING_UPSIDE_DOWN);
  // 中断之后方向没有变也要再报告一次，系统可能是这时才开始听的
  now += 60000;
  changes = 0;
  assert(roll(&d, 180, 400, &changes) == FACING_UPSIDE_DOWN && changes == 1);
}

int main(void) {
  conversion();
  encoding();
  light();
  detection();
  puts("motion event: ok");
}
