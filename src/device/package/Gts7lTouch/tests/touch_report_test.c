// 编译：gcc -Wall -Wextra -Werror -fsanitize=address,undefined -I.. touch_report_test.c ../TouchReport.c
#include "TouchReport.h"
#include <stdio.h>
#include <string.h>

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("%d: %s\n", __LINE__, #x); } } while (0)

// 只认识这里用到的短条目，检查描述符结构完整，并返回输入报告的位数
static unsigned input_bits(const uint8_t *d, size_t size, unsigned *collections, unsigned *usages) {
  unsigned bits = 0, report_size = 0, report_count = 0, depth = 0, local = 0;
  size_t at = 0;
  *collections = *usages = 0;
  while (at < size) {
    unsigned length = (d[at] & 3) == 3 ? 4 : d[at] & 3, value = 0;
    CHECK(at + 1 + length <= size);
    for (unsigned i = 0; i < length; i++) value |= (unsigned)d[at + 1 + i] << 8 * i;
    switch (d[at] & 0xFC) {
      case 0x74: report_size = value; break;
      case 0x94: report_count = value; break;
      case 0x08: local++; break;
      case 0xA0: depth++; ++*collections; local = 0; break;
      case 0xC0: CHECK(depth > 0); depth--; break;
      case 0x80:
        bits += report_size * report_count;
        if (!(value & 1)) { CHECK(local == report_count); *usages += local; }
        local = 0;
        break;
    }
    at += 1 + length;
  }
  CHECK(depth == 0 && at == size);
  return bits;
}

int main(void) {
  unsigned collections, usages;
  CHECK(input_bits(touch_descriptor, touch_descriptor_size, &collections, &usages) == 8 * TOUCH_REPORT_SIZE && collections == 11 && usages == 70);
  CHECK(input_bits(button_descriptor, button_descriptor_size, &collections, &usages) == 8 && collections == 1 && usages == 4);

  struct touch_tracker t = {0};
  uint8_t r[TOUCH_REPORT_SIZE];
  struct nvt_contact c[2] = {{.id = 3, .size = 5, .x = 1599, .y = 2559}, {.id = 0, .size = 5, .x = 0x123, .y = 0x456}};
  CHECK(touch_encode(&t, c, 0, r) == 0);
  CHECK(touch_encode(&t, c, 2, r) == 1);
  CHECK(!memcmp(r, (uint8_t[]){7, 1, 0x23, 1, 0x56, 4}, 6) && !memcmp(r + 18, (uint8_t[]){7, 4, 0x3F, 6, 0xFF, 9}, 6) && r[6] == 4);
  CHECK(touch_encode(&t, c, 2, r) == 0);
  c[0].x = 1598;
  CHECK(touch_encode(&t, c, 2, r) == 1);
  CHECK(touch_encode(&t, c, 1, r) == 1 && !memcmp(r, (uint8_t[]){4, 1, 0x23, 1, 0x56, 4}, 6) && r[18] == 7);   // 抬起时坐标不变
  CHECK(touch_encode(&t, c, 0, r) == 1 && r[18] == 4 && r[20] == 0x3E);
  CHECK(touch_encode(&t, c, 0, r) == 0);

  // 边缘标记只由按下的位置决定，之后一直保持到抬起
  static const struct { uint16_t x, y; unsigned edge; } starts[] = {{800, 2530, 1}, {800, 2500, 0}, {800, 10, 1}, {5, 1200, 1}, {1590, 1200, 1}, {800, 1200, 0}};
  for (unsigned i = 0; i < sizeof starts / sizeof *starts; i++) {
    c[0] = (struct nvt_contact){.id = 3, .size = 5, .x = starts[i].x, .y = starts[i].y};
    touch_encode(&t, c, 1, r); CHECK(touch_edges(&t) == starts[i].edge << 3);
    c[0].x = 700; c[0].y = i & 1 ? 2559 : 1000;
    touch_encode(&t, c, 1, r); CHECK(touch_edges(&t) == starts[i].edge << 3);
    touch_encode(&t, c, 0, r); CHECK(touch_edges(&t) == starts[i].edge << 3);
  }
  // 笔靠近：已按下的手指先取消再抬起，新来的不算，笔离开后也要等手指抬起才恢复
  {
    struct touch_tracker t2 = {0};
    struct palm_filter palms = {0};
    struct nvt_contact two[2] = {{.id = 0, .size = 5, .x = 100, .y = 200}, {.id = 4, .size = 9, .x = 900, .y = 1500}}, kept[NVT_CONTACTS];
    CHECK(palm_reject(&palms, two, 1, false, kept) == 1 && kept[0].id == 0 && !touch_cancel(&t2, palms.rejected, r));
    CHECK(touch_encode(&t2, kept, 1, r) && r[0] == 7);
    CHECK(palm_reject(&palms, two, 2, true, kept) == 0 && palms.rejected == 0x11);
    CHECK(touch_cancel(&t2, palms.rejected, r) && r[0] == 15 && r[1] == 1 && r[2] == 100 && r[6 * 4] == 4);
    CHECK(touch_encode(&t2, kept, 0, r) && r[0] == 4 && !touch_cancel(&t2, palms.rejected, r) && !touch_encode(&t2, kept, 0, r));
    CHECK(palm_reject(&palms, two, 2, false, kept) == 0 && palm_reject(&palms, two + 1, 1, false, kept) == 0);
    CHECK(palm_reject(&palms, two, 2, false, kept) == 1 && kept[0].id == 0);      // 0 号抬起后又按下，4 号还是手掌
    CHECK(palm_reject(&palms, two, 0, true, kept) == 0 && palm_reject(&palms, two, 2, false, kept) == 2);
  }
  // 双击：按下时刻、抬起时刻、位置、按住期间移动的距离
  static const struct { unsigned down1, up1, x1, move1, down2, up2, x2; bool result; } taps[] = {
      {1000, 1080, 800, 0, 1200, 1280, 820, true},   {1000, 1080, 800, 0, 1600, 1680, 800, false}, {1000, 1500, 800, 0, 1600, 1680, 800, false},
      {1000, 1080, 800, 90, 1200, 1280, 800, false}, {1000, 1080, 800, 0, 1200, 1280, 1200, false}, {1000, 1080, 800, 0, 1200, 1700, 800, false}};
  for (unsigned i = 0; i < sizeof taps / sizeof *taps; i++) {
    struct double_tap d = {0};
    CHECK(!touch_double_tap(&d, c, 0, 500));
    c[0] = (struct nvt_contact){.id = 1, .size = 5, .x = (uint16_t)taps[i].x1, .y = 900};
    CHECK(!touch_double_tap(&d, c, 1, taps[i].down1));
    c[0].x = (uint16_t)(taps[i].x1 + taps[i].move1);
    CHECK(!touch_double_tap(&d, c, 1, taps[i].up1 - 10) && !touch_double_tap(&d, c, 0, taps[i].up1));
    c[0].x = (uint16_t)taps[i].x2;
    CHECK(!touch_double_tap(&d, c, 1, taps[i].down2) && touch_double_tap(&d, c, 0, taps[i].up2) == taps[i].result);
    // 双击之后的下一次点按不会再算一次双击
    CHECK(!touch_double_tap(&d, c, 1, taps[i].up2 + 700) && !touch_double_tap(&d, c, 0, taps[i].up2 + 760));
  }
  struct double_tap d = {0};
  CHECK(!touch_double_tap(&d, c, 2, 1000) && !touch_double_tap(&d, c, 0, 1050) && !touch_double_tap(&d, c, 1, 1200) && !touch_double_tap(&d, c, 0, 1250));
  // 方向：每次只置一位，四个方向各不相同，转四次回到原处；描述符正好描述 1 字节
  for (unsigned q = 0; q < 8; q++) {
    const uint8_t now = facing_report(q);
    CHECK(now && !(now & (now - 1)) && !(now & 0xE1) && now == facing_report(q + 4));
    for (unsigned other = q + 1; other < q + 4; other++) CHECK(now != facing_report(other));
  }
  int depth = 0, bits = 0, size = 0, number = 0;
  for (size_t i = 0; i < facing_descriptor_size; i += 1 + (facing_descriptor[i] & 3)) {
    // 最后一项（结束集合）没有数据，后面也没有字节可读
    const uint8_t item = facing_descriptor[i] & 0xfc, value = facing_descriptor[i] & 3 ? facing_descriptor[i + 1] : 0;
    if (item == 0xa0) depth++;
    if (item == 0xc0) depth--;
    if (item == 0x74) size = value;
    if (item == 0x94) number = value;
    if (item == 0x80) bits += size * number;
  }
  CHECK(!depth && bits == 8);
  printf("%s：%d 项检查，%d 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
