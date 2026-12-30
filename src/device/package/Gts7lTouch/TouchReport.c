#include "TouchReport.h"

#define LOW(n) ((n) & 0xFF)
#define HIGH(n) ((n) >> 8)

// 一个触点 6 字节：4 个标志位和 4 位填充、编号、x、y。物理尺寸以 0.01 厘米为单位（11 英寸）
#define FINGER \
  0x05, 0x0D, 0x09, 0x22, 0xA1, 0x02,                               /* 数字化仪 / Finger，逻辑集合 */ \
  0x15, 0x00, 0x25, 0x01, 0x35, 0x00, 0x45, 0x00, 0x65, 0x00, 0x55, 0x00, \
  0x75, 0x01, 0x95, 0x04, 0x09, 0x42, 0x09, 0x32, 0x09, 0x47, 0x09, 0x34, 0x81, 0x02, /* Tip Switch, In Range, Touch Valid, Untouch */ \
  0x75, 0x04, 0x95, 0x01, 0x81, 0x03, \
  0x75, 0x08, 0x26, 0xFF, 0x00, 0x09, 0x51, 0x81, 0x02,             /* Contact Identifier */ \
  0x05, 0x01, 0x75, 0x10, 0x65, 0x11, 0x55, 0x0E, \
  0x26, LOW(TOUCH_WIDTH), HIGH(TOUCH_WIDTH), 0x46, LOW(1483), HIGH(1483), 0x09, 0x30, 0x81, 0x02, \
  0x26, LOW(TOUCH_HEIGHT), HIGH(TOUCH_HEIGHT), 0x46, LOW(2373), HIGH(2373), 0x09, 0x31, 0x81, 0x02, \
  0xC0

const uint8_t touch_descriptor[] = {
  0x05, 0x0D, 0x09, 0x04, 0xA1, 0x01,                               // 数字化仪 / Touch Screen
  FINGER, FINGER, FINGER, FINGER, FINGER, FINGER, FINGER, FINGER, FINGER, FINGER,
  0xC0,
};
const size_t touch_descriptor_size = sizeof touch_descriptor;

const uint8_t button_descriptor[] = {
  0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01,                               // 消费类控制
  0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x04,
  0x09, 0x40, 0x09, 0x30, 0x09, 0xE9, 0x09, 0xEA, 0x81, 0x02,       // Menu（主屏幕）、Power、Volume Up、Volume Down
  0x81, 0x03,
  0xC0,
};
const size_t button_descriptor_size = sizeof button_descriptor;

enum { EDGE = 48 };                               // 像素，约 4.5 毫米

static uint8_t at_edge(const struct nvt_contact *c) {
  return c->x < EDGE || c->y < EDGE || c->x > TOUCH_WIDTH - EDGE || c->y > TOUCH_HEIGHT - EDGE;
}

static void write_finger(uint8_t report[TOUCH_REPORT_SIZE], const struct touch_tracker *t, unsigned i, uint8_t flags) {
  uint8_t *r = report + 6 * i;
  r[0] = flags;
  r[1] = (uint8_t)(i + 1);
  r[2] = LOW(t->fingers[i].x); r[3] = HIGH(t->fingers[i].x);
  r[4] = LOW(t->fingers[i].y); r[5] = HIGH(t->fingers[i].y);
}

int palm_reject(struct palm_filter *p, const struct nvt_contact *contacts, int count, bool pen_near, struct nvt_contact kept[NVT_CONTACTS]) {
  unsigned present = 0;
  int left = 0;
  for (int i = 0; i < count; i++) {
    const struct nvt_contact *c = &contacts[i];
    const int dx = (int)c->x - p->at[c->id].x, dy = (int)c->y - p->at[c->id].y;
    if (!p->lost || dx * dx + dy * dy <= PALM_MOVED * PALM_MOVED) present |= 1u << c->id;
  }
  p->lost = false;
  if (pen_near) {                                 // 笔在附近时，屏幕上的全都当作手掌
    for (int i = 0; i < count; i++) present |= 1u << contacts[i].id;
    p->rejected = present;
  }
  p->rejected &= present;
  for (int i = 0; i < count; i++) {
    const struct nvt_contact *c = &contacts[i];
    if (!(p->rejected >> c->id & 1)) { kept[left++] = *c; continue; }
    p->at[c->id].x = c->x; p->at[c->id].y = c->y;
  }
  return left;
}

void palm_lost(struct palm_filter *p) { p->lost = true; }

int touch_cancel(const struct touch_tracker *t, unsigned rejected, uint8_t report[TOUCH_REPORT_SIZE]) {
  int cancelled = 0;
  for (unsigned i = 0; i < NVT_CONTACTS; i++) {
    const int now = t->fingers[i].down && (rejected >> i & 1);
    cancelled |= now;
    write_finger(report, t, i, now ? 15 : t->fingers[i].down ? 7 : 4);   // 同时有 Tip Switch 和 Untouch 表示取消
  }
  return cancelled;
}

int touch_encode(struct touch_tracker *t, const struct nvt_contact *contacts, int count, uint8_t report[TOUCH_REPORT_SIZE]) {
  int changed = 0;
  unsigned present = 0;
  for (int i = 0; i < count; i++) {
    const struct nvt_contact *c = &contacts[i];
    if (!t->fingers[c->id].down || t->fingers[c->id].x != c->x || t->fingers[c->id].y != c->y) changed = 1;
    if (!t->fingers[c->id].down) t->fingers[c->id].edge = at_edge(c);
    t->fingers[c->id].down = 1;
    t->fingers[c->id].x = c->x;
    t->fingers[c->id].y = c->y;
    present |= 1u << c->id;
  }
  for (unsigned i = 0; i < NVT_CONTACTS; i++) {
    if (t->fingers[i].down && !(present >> i & 1)) { t->fingers[i].down = 0; changed = 1; }
    write_finger(report, t, i, t->fingers[i].down ? 7 : 4);
  }
  return changed;
}

bool touch_should_read(const struct touch_recovery *r, bool interrupted, bool down, uint64_t now) {
  return interrupted || r->pending || (down && now - r->good >= TOUCH_CHECK_EVERY);
}

bool touch_after_read(struct touch_recovery *r, bool good, uint64_t now) {
  if (good) { r->good = now; r->pending = false; return false; }
  if (!r->pending) { r->failed = now; r->pending = true; }
  if (now - r->failed < TOUCH_LOST_AFTER) return false;
  r->pending = false;
  return true;
}

unsigned touch_edges(const struct touch_tracker *t) {
  unsigned mask = 0;
  for (unsigned i = 0; i < NVT_CONTACTS; i++) mask |= (unsigned)t->fingers[i].edge << i;
  return mask;
}

static bool near(const struct double_tap *t, const struct nvt_contact *c, int distance) {
  const int dx = (int)c->x - t->x, dy = (int)c->y - t->y;
  return dx * dx + dy * dy <= distance * distance;
}

bool touch_double_tap(struct double_tap *t, const struct nvt_contact *contacts, int count, uint64_t now) {
  if (count > 1) { t->down = t->moved = true; return false; }
  if (count == 1) {
    if (t->down) { t->moved |= !near(t, contacts, 60); return false; }
    t->second = t->once && now - t->ended <= 400 && near(t, contacts, 200);
    t->down = true; t->moved = false; t->began = now;
    t->x = contacts->x; t->y = contacts->y;
    return false;
  }
  if (!t->down) return false;
  const bool tap = !t->moved && now - t->began <= 300, done = tap && t->second;
  t->down = false; t->ended = now;
  t->once = tap && !done;
  return done;
}

uint8_t buttons_held(const struct button_mixer *m) {
  uint8_t all = 0;
  for (unsigned i = 0; i < BUTTON_SOURCES; i++) all |= m->held[i];
  return all;
}

bool buttons_report(const struct button_mixer *m, uint8_t *report) {
  *report = buttons_held(m);
  return *report != m->reported;
}

void buttons_delivered(struct button_mixer *m, uint8_t report) { m->reported = report; m->failures = 0; }

unsigned buttons_refused(struct button_mixer *m) {
  if (m->failures < 5) m->failures++;
  return 25u << m->failures;                      // 50 毫秒开始，最长 800 毫秒
}
