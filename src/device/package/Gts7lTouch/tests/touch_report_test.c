// 运行：run.sh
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

// 照驱动的读取循环走一遍：每毫秒一步，按下、抬起时芯片各发一次中断。lost 是抬起之后有多少毫秒读不到，返回系统什么时候知道手指离开了，-1 表示一直不知道
static int lift_reported(uint64_t lost, bool *cancelled) {
  const uint64_t lift = 2000;
  const struct nvt_contact finger = {.id = 0, .size = 5, .x = 800, .y = 2550};
  struct touch_tracker t = {0};
  struct touch_recovery r = {0};
  uint8_t report[TOUCH_REPORT_SIZE];
  int count = 0;
  *cancelled = false;
  for (uint64_t now = 1000; now < 6000; now += count > 0 || r.pending ? 3 : 8) {
    const bool interrupted = now == 1000 || (now >= lift && now < lift + 3);
    if (!touch_should_read(&r, interrupted, count > 0, now)) continue;
    const bool good = now < lift || now >= lift + lost;
    if (good) {
      count = now < lift;
      touch_encode(&t, &finger, count, report);
    }
    if (touch_after_read(&r, good, now)) { count = 0; *cancelled = touch_cancel(&t, ~0u, report); touch_encode(&t, NULL, 0, report); }
    if (!t.fingers[0].down) return (int)(now - lift);
  }
  return -1;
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
    // 手掌被忽略时断流，恢复后没有先读到空的一帧。仍在原处附近的还是手掌；编号相同、位置却远的是新来的手指
    CHECK(palm_reject(&palms, two, 2, true, kept) == 0);
    palm_lost(&palms);
    two[0].x += 90; two[0].y += 90; two[1].x = 300; two[1].y = 400;
    CHECK(palm_reject(&palms, two, 2, false, kept) == 1 && kept[0].id == 4 && palms.rejected == 1);
    CHECK(palm_reject(&palms, two, 2, false, kept) == 1);
    two[0].x = 1500;                                                              // 没有断流时，手掌可以慢慢滑远
    CHECK(palm_reject(&palms, two, 2, false, kept) == 1 && palms.rejected == 1);
    palm_lost(&palms);                                                            // 断流后手掌已经抬起，编号不在了
    CHECK(palm_reject(&palms, two + 1, 1, false, kept) == 1 && !palms.rejected);
    palm_lost(&palms);                                                            // 笔还在附近时都不算
    CHECK(palm_reject(&palms, two, 2, true, kept) == 0 && palms.rejected == 0x11);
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
  // 抬起的那一帧没有读到：补读；一直读不到就取消
  bool cancelled;
  CHECK(lift_reported(0, &cancelled) <= 3 && !cancelled);
  for (uint64_t lost = 1; lost <= 90; lost++) CHECK(lift_reported(lost, &cancelled) >= 0 && lift_reported(lost, &cancelled) <= (int)lost + 6 && !cancelled);
  const int gone = lift_reported(100000, &cancelled);
  CHECK(gone >= TOUCH_LOST_AFTER && gone <= TOUCH_LOST_AFTER + 6 && cancelled);
  // 静止的长按：没有中断也没有失败时，只是每秒核对一次，不会取消
  {
    struct touch_recovery r = {0};
    int reads = 0;
    for (uint64_t now = 1000; now < 61000; now += 3)
      if (touch_should_read(&r, now == 1000, now > 1000, now)) { reads++; CHECK(!touch_after_read(&r, true, now)); }
    CHECK(reads >= 55 && reads <= 61);
    CHECK(!touch_should_read(&r, false, false, 100000));                             // 没有手指时只等中断
  }
  // 取消以后不再补读，等下一次中断；中间成功一次就重新计时
  {
    struct touch_recovery r = {0};
    CHECK(!touch_after_read(&r, false, 5000) && touch_should_read(&r, false, false, 5003) && !touch_after_read(&r, false, 5099));
    CHECK(!touch_after_read(&r, true, 5102) && !touch_should_read(&r, false, true, 5105) && !touch_after_read(&r, false, 5110) && !touch_after_read(&r, false, 5209));
    CHECK(touch_after_read(&r, false, 5210) && !touch_should_read(&r, false, false, 9000) && touch_should_read(&r, true, false, 9000));
    CHECK(!touch_after_read(&r, false, 9000) && touch_after_read(&r, false, 9100));
  }
  // 多指时全部取消，之后同一个编号再按下算新的触摸，不继承边缘手势
  {
    struct touch_tracker t3 = {0};
    const struct nvt_contact two[2] = {{.id = 0, .size = 5, .x = 800, .y = 2550}, {.id = 6, .size = 5, .x = 300, .y = 900}}, again = {.id = 0, .size = 5, .x = 800, .y = 1200};
    CHECK(touch_encode(&t3, two, 2, r) && touch_edges(&t3) == 1);
    CHECK(touch_cancel(&t3, ~0u, r) && r[0] == 15 && r[36] == 15 && r[6] == 4 && touch_encode(&t3, NULL, 0, r) && r[0] == 4 && r[36] == 4);
    CHECK(!touch_cancel(&t3, ~0u, r) && !touch_encode(&t3, NULL, 0, r));
    CHECK(touch_encode(&t3, &again, 1, r) && r[0] == 7 && touch_edges(&t3) == 0);
  }

  // 按住音量加，熄屏时双击唤醒，再松开双击产生的主屏幕键：4、5、4，物理松手才是 0
  for (uint8_t key = BUTTON_POWER; key <= BUTTON_VOLUME_DOWN; key *= 2) {
    struct button_mixer m = {0};
    uint8_t sent;
    m.held[BUTTONS_KEYS] = key;
    CHECK(buttons_report(&m, &sent) && sent == key && buttons_report(&m, &sent) && sent == key);   // 系统没有收下，仍要再发
    buttons_delivered(&m, sent); CHECK(!buttons_report(&m, &sent));
    m.held[BUTTONS_DOUBLE_TAP] = BUTTON_HOME;
    CHECK(buttons_report(&m, &sent) && sent == (key | BUTTON_HOME)); buttons_delivered(&m, sent);
    m.held[BUTTONS_DOUBLE_TAP] = 0;
    CHECK(buttons_report(&m, &sent) && sent == key && buttons_held(&m) == key); buttons_delivered(&m, sent);
    m.held[BUTTONS_KEYS] = 0;
    CHECK(buttons_report(&m, &sent) && sent == 0); buttons_delivered(&m, sent); CHECK(!buttons_report(&m, &sent));
  }
  // 按下已经送到，松开一直没有被收下：隔一段时间再试，间隔越来越长但有上限，收下以后从头算起
  {
    struct button_mixer m = {.held = {[BUTTONS_KEYS] = BUTTON_POWER}};
    uint8_t sent;
    CHECK(buttons_report(&m, &sent)); buttons_delivered(&m, sent);
    m.held[BUTTONS_KEYS] = 0;
    unsigned waited = 0, tries = 0, pause = 0;
    for (; waited < 60000; tries++) { CHECK(buttons_report(&m, &sent) && sent == 0); pause = buttons_refused(&m); waited += pause; }
    CHECK(pause == 800 && tries > 70 && tries < 90);
    CHECK(buttons_report(&m, &sent)); buttons_delivered(&m, sent); CHECK(!buttons_report(&m, &sent));
    m.held[BUTTONS_KEYS] = BUTTON_POWER; CHECK(buttons_report(&m, &sent) && buttons_refused(&m) == 50);
  }
  // 两个来源按住同一个键，都松开才算松开
  {
    struct button_mixer m = {.held = {[BUTTONS_KEYS] = BUTTON_POWER, [BUTTONS_SCRIPT] = BUTTON_POWER}};
    uint8_t sent;
    CHECK(buttons_report(&m, &sent) && sent == BUTTON_POWER); buttons_delivered(&m, sent);
    m.held[BUTTONS_SCRIPT] = 0;
    CHECK(!buttons_report(&m, &sent));
    m.held[BUTTONS_KEYS] = 0;
    CHECK(buttons_report(&m, &sent) && sent == 0);
  }

  struct double_tap d = {0};
  CHECK(!touch_double_tap(&d, c, 2, 1000) && !touch_double_tap(&d, c, 0, 1050) && !touch_double_tap(&d, c, 1, 1200) && !touch_double_tap(&d, c, 0, 1250));
  printf("%s：%d 项检查，%d 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
