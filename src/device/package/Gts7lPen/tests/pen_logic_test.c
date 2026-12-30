// 编译：gcc -Wall -Wextra -Werror -fsanitize=address,undefined -I.. pen_logic_test.c ../PenLogic.c -lm
#include "PenLogic.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("%d: %s\n", __LINE__, #x); } } while (0)

static void packet(uint8_t d[PEN_PACKET_SIZE], unsigned flags, unsigned x, unsigned y, unsigned pressure, unsigned height, int tx, int ty) {
  memset(d, 0, PEN_PACKET_SIZE);
  d[0] = (uint8_t)(flags | 1);
  d[1] = (uint8_t)(x >> 8); d[2] = (uint8_t)x; d[3] = (uint8_t)(y >> 8); d[4] = (uint8_t)y;
  d[5] = (uint8_t)(0xA0 | pressure >> 8); d[6] = (uint8_t)pressure; d[7] = (uint8_t)height;
  d[8] = (uint8_t)(int8_t)tx; d[9] = (uint8_t)(int8_t)ty;
}

static void info(void) {
  struct pen_info i;
  uint8_t d[PEN_QUERY_SIZE] = {0};
  CHECK(!pen_parse_info(d, &i));
  static const uint8_t good[] = {0x0F, 0x58, 0x80, 0x37, 0x50, 0x0F, 0xFF, 0x12, 0x34, 0x45, 0x01, 63, 63, 255};
  memcpy(d + 16, good, sizeof good);
  CHECK(pen_parse_info(d, &i) && i.x == PEN_SENSOR_X && i.y == PEN_SENSOR_Y && i.pressure == PEN_PRESSURE);
  CHECK(i.firmware == 0x1234 && i.chip == 0x45 && i.tilt_x == 63 && i.tilt_y == 63 && i.distance == 255);
  d[17] = d[18] = 0;
  CHECK(!pen_parse_info(d, &i));
}

static void packets(void) {
  uint8_t d[PEN_PACKET_SIZE];
  struct pen_sample s = {0};
  // 传感器横轴反向后对应屏幕纵轴
  packet(d, 0x90, 0, 0, 0x123, 7, 10, -20);
  CHECK(pen_parse_packet(d, &s) == PEN_COORDINATES && s.x == 0 && s.y == PEN_HEIGHT);
  CHECK(s.near && s.tip && !s.button && !s.eraser && s.pressure == 0x123 && s.distance == 7 && s.tilt_x == -20 && s.tilt_y == -10);
  packet(d, 0xE0, PEN_SENSOR_X, PEN_SENSOR_Y, 0, 200, -128, 0);
  CHECK(pen_parse_packet(d, &s) == PEN_COORDINATES && s.x == PEN_WIDTH && s.y == 0);
  CHECK(!s.tip && s.button && s.eraser && s.tilt_y == 127);
  packet(d, 0x90, PEN_SENSOR_X + 1, 0, 0, 0, 0, 0);
  CHECK(pen_parse_packet(d, &s) == PEN_OTHER);
  packet(d, 0x90, 0, PEN_SENSOR_Y + 1, 0, 0, 0, 0);
  CHECK(pen_parse_packet(d, &s) == PEN_OTHER);
  packet(d, 0, 0, 0, 0, 0, 0, 0);
  CHECK(pen_parse_packet(d, &s) == PEN_GONE);
  memset(d, 0, sizeof d);
  d[0] = 13; d[1] = 10; d[3] = 0x80;
  CHECK(pen_parse_packet(d, &s) == PEN_COVER_CLOSED);
  d[3] = 0;
  CHECK(pen_parse_packet(d, &s) == PEN_COVER_OPEN);
  for (unsigned kind = 0; kind < 16; kind++) {
    memset(d, 0xFF, sizeof d);
    d[0] = (uint8_t)(0xF0 | kind);
    if (kind != 1) CHECK(pen_parse_packet(d, &s) == PEN_OTHER);
  }
}

static void tracking(void) {
  uint8_t d[PEN_PACKET_SIZE];
  struct pen_tracker t = {0};
  packet(d, 0x80, 100, 200, 0, 90, 0, 0);
  CHECK(!pen_update(&t, d, 1000) && !t.now.near);        // 第一个坐标丢掉
  CHECK(pen_update(&t, d, 1005) && t.now.near && !t.now.tip && t.now.x == 200);
  packet(d, 0x90, 100, 300, 500, 0, 0, 0);
  CHECK(pen_update(&t, d, 1010) && t.now.tip && t.now.pressure == 500);
  CHECK(!pen_expire(&t, 1209) && pen_expire(&t, 1210));
  CHECK(!t.now.near && !t.now.tip && !t.now.pressure && t.now.x == 300);   // 离开时位置不变
  CHECK(!pen_expire(&t, 5000));
  CHECK(!pen_update(&t, d, 6000) && pen_update(&t, d, 6005));
  packet(d, 0, 0, 0, 0, 0, 0, 0);
  CHECK(pen_update(&t, d, 6010) && !t.now.near && t.now.x == 300);
  CHECK(!pen_update(&t, d, 6015));
  // 只来过一个坐标就没有了，不该报告任何东西
  packet(d, 0x80, 1, 1, 0, 0, 0, 0);
  CHECK(!pen_update(&t, d, 7000) && !pen_expire(&t, 8000) && !t.first);
}

static unsigned bits(const uint8_t *d, size_t size) {
  unsigned total = 0, width = 0, count = 0, local = 0;
  int depth = 0;
  for (size_t at = 0; at < size;) {
    const unsigned length = d[at] & 3;
    unsigned value = 0;
    CHECK(at + 1 + length <= size);
    for (unsigned i = 0; i < length; i++) value |= (unsigned)d[at + 1 + i] << 8 * i;
    switch (d[at] & 0xFC) {
      case 0x74: width = value; break;
      case 0x94: count = value; break;
      case 0x24: CHECK(length == 1 ? value < 128 : value < 32768); break;   // 最大值是有符号数
      case 0x08: local++; break;
      case 0xA0: depth++; local = 0; break;
      case 0xC0: depth--; CHECK(depth >= 0); break;
      case 0x80: total += width * count; if (!(value & 1)) CHECK(local == count); local = 0; break;
    }
    at += 1 + length;
  }
  CHECK(depth == 0);
  return total;
}

static void reports(void) {
  CHECK(bits(pen_descriptor, pen_descriptor_size) == 8 * PEN_REPORT_SIZE);
  CHECK(bits(cover_descriptor, cover_descriptor_size) == 8 * COVER_REPORT_SIZE);
  uint8_t r[PEN_REPORT_SIZE];
  pen_encode(&(struct pen_sample){.near = true, .tip = true, .x = 0x1234, .y = 0x5678, .pressure = 0xABC, .distance = 9}, r);
  static const uint8_t wanted[] = {3, 9, 0x34, 0x12, 0x78, 0x56, 0xBC, 0x0A};
  CHECK(!memcmp(r, wanted, sizeof r));
  pen_encode(&(struct pen_sample){.near = true, .button = true, .eraser = true}, r);
  CHECK(r[0] == 14);
}

static void directions(void) {
  double worst_zenith = 0, worst_azimuth = 0;
  for (int tx = -63; tx <= 63; tx++)
    for (int ty = -63; ty <= 63; ty++) {
      const struct pen_direction d = pen_direction(tx, ty);
      const double x = tan(tx * M_PI / 180), y = -tan(ty * M_PI / 180);
      worst_zenith = fmax(worst_zenith, fabs(d.zenith / 65536.0 - atan(hypot(x, y))));
      if (tx || ty) worst_azimuth = fmax(worst_azimuth, fabs(remainder(d.azimuth / 65536.0 - atan2(y, x), 2 * M_PI)));
    }
  printf("largest error: zenith %.5f, azimuth %.5f rad\n", worst_zenith, worst_azimuth);
  CHECK(worst_zenith < 0.001 && worst_azimuth < 0.001);
  CHECK(!pen_direction(0, 0).zenith && !pen_direction(0, 0).azimuth);
  pen_direction(-128, 127);                              // 超出范围的值不能越界
  CHECK(pen_grams(0) == 0 && pen_grams(PEN_PRESSURE) == PEN_GRAMS << 16 && pen_grams(0xFFFF) == PEN_GRAMS << 16);
  CHECK(pen_height(0) == 0 && pen_height(255) == PEN_HOVER << 16);
}

static void strokes(void) {
  const uint16_t from[] = {14000, 100}, to[] = {100, 22000};
  struct pen_sample s = {0};
  int samples = 0, drawn = 0, peak = 0;
  for (int i = 0; pen_stroke(&s, i, 40, from, to); i++) {
    samples++; drawn += s.tip;
    if (s.pressure > peak) peak = s.pressure;
    CHECK(s.x <= PEN_WIDTH && s.y <= PEN_HEIGHT && s.pressure <= PEN_PRESSURE && s.tip == (s.pressure > 0) && (!s.tip || s.near));
    if (i == 0) CHECK(s.near && !s.tip && s.x == from[0] && s.y == from[1]);
  }
  CHECK(samples == 40 + 2 * STROKE_HOVER + 1 && drawn == 40 && peak > 3000);
  CHECK(!s.near && !s.tip && s.x == to[0] && s.y == to[1]);
}

static void summaries(void) {
  const uint16_t from[] = {14000, 100}, to[] = {100, 22000};
  struct pen_summary sum = {0};
  struct pen_sample s = {0};
  for (int i = 0; pen_stroke(&s, i, 40, from, to); i++) pen_summarise(&sum, &s);
  CHECK(sum.strokes == 1 && sum.drawing == 40 && sum.points == 40 && sum.hovering == 2 * STROKE_HOVER && !sum.clicks && !sum.down);
  CHECK(sum.pressure > 3000 && sum.left < sum.right && sum.top < sum.bottom && sum.right <= PEN_WIDTH && sum.bottom <= PEN_HEIGHT);
  // 第二笔的压力和范围重新计算；倾角取最大的一次；一直按着侧键只算一次
  const struct pen_sample second[] = {
    {.near = true, .button = true}, {.near = true, .button = true, .tip = true, .x = 50, .y = 60, .pressure = 9, .tilt_x = -10, .tilt_y = 3},
    {.near = true, .tip = true, .x = 40, .y = 70, .pressure = 7, .tilt_x = -128, .tilt_y = -128}, {.near = true, .button = true}, {.near = false}};
  for (unsigned i = 0; i < sizeof(second) / sizeof(*second); i++) pen_summarise(&sum, &second[i]);
  CHECK(sum.strokes == 2 && sum.points == 2 && sum.drawing == 42 && sum.clicks == 2 && sum.pressure == 9);
  CHECK(sum.left == 40 && sum.right == 50 && sum.top == 60 && sum.bottom == 70 && sum.tilt_x == -128 && sum.tilt_y == -128);
}

static void cover(void) {
  struct cover_tracker t = {0};
  CHECK(!cover_update(&t, false, 0) && !cover_update(&t, true, 100) && !cover_update(&t, true, 139));
  CHECK(cover_update(&t, true, 140) && t.closed && !cover_update(&t, true, 200));
  CHECK(!cover_update(&t, false, 210) && !cover_update(&t, true, 220) && !cover_update(&t, true, 400) && t.closed);   // 抖动
  CHECK(!cover_update(&t, false, 500) && cover_update(&t, false, 540) && !t.closed);
}

int main(void) {
  info(); packets(); tracking(); reports(); directions(); strokes(); summaries(); cover();
  printf("%d checks, %d failures\n", checks, failures);
  return failures != 0;
}
