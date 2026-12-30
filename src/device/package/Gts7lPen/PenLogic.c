#include "PenLogic.h"

#define LOW(n) ((n) & 0xFF)
#define HIGH(n) ((n) >> 8 & 0xFF)

static uint16_t word(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

enum { QUERY_AT = 16, QUERY_MARK = 0x0F };

bool pen_parse_info(const uint8_t data[PEN_QUERY_SIZE], struct pen_info *info) {
  const uint8_t *q = data + QUERY_AT;
  if (q[0] != QUERY_MARK) return false;
  *info = (struct pen_info){word(q + 1), word(q + 3), word(q + 5), word(q + 7), q[9], q[11], q[12], q[13]};
  return info->x && info->y && info->pressure;
}

bool pen_usable(const struct pen_info *i) {
  const int difference = i->x * 10 - i->y * 16;
  // 长边 200 到 270 毫米，长宽比和 1.6 相差不到 2%。压力直接按 PEN_PRESSURE 交给系统，所以必须一致
  return i->x >= 20000 && i->x <= 27000 && difference * 50 <= i->y * 16 && -difference * 50 <= i->y * 16 && i->pressure == PEN_PRESSURE;
}

static uint16_t scale(uint32_t value, uint32_t from, uint32_t to) { return (uint16_t)((value * to + from / 2) / from); }

// 第 0 字节的低 4 位是包的种类，坐标包的高 4 位是状态
enum { KIND_COORDINATES = 1, KIND_NOTICE = 13, NOTICE_COVER = 10 };
enum { NEAR = 0x80, ERASER = 0x40, BUTTON = 0x20, TIP = 0x10 };

enum pen_packet pen_parse_packet(const uint8_t d[PEN_PACKET_SIZE], const struct pen_range *range, struct pen_sample *s) {
  const unsigned kind = d[0] & 0x0F;
  if (kind == KIND_NOTICE && d[1] == NOTICE_COVER) return d[3] & 0x80 ? PEN_COVER_CLOSED : PEN_COVER_OPEN;
  if (kind != KIND_COORDINATES) return PEN_OTHER;
  if (!(d[0] & NEAR)) return PEN_GONE;
  const uint16_t x = word(d + 1), y = word(d + 3);
  if (!range->x || !range->y || x > range->x || y > range->y) return PEN_OTHER;
  s->near = true;
  s->tip = d[0] & TIP;
  s->button = d[0] & BUTTON;
  s->eraser = d[0] & ERASER;
  s->pressure = (uint16_t)((d[5] & 0x0F) << 8 | d[6]);
  s->distance = d[7];
  // 传感器的横轴反向，再交换两轴
  s->x = scale(y, range->y, PEN_WIDTH);
  s->y = scale((uint32_t)(range->x - x), range->x, PEN_HEIGHT);
  s->tilt_x = (int8_t)d[9];
  s->tilt_y = (int8_t)(d[8] == 0x80 ? 127 : -(int8_t)d[8]);
  return PEN_COORDINATES;
}

static bool leave(struct pen_tracker *t) {
  const bool was = t->now.near;
  t->now.near = t->now.tip = t->now.button = t->now.eraser = false;   // 位置保持最后的值
  t->now.pressure = 0;
  t->first = false;
  return was;
}

bool pen_update(struct pen_tracker *t, const uint8_t data[PEN_PACKET_SIZE], uint64_t now) {
  struct pen_sample next = t->now;
  switch (pen_parse_packet(data, &t->range, &next)) {
    case PEN_GONE: return leave(t);
    case PEN_COORDINATES: break;
    default: return false;
  }
  t->seen = now;
  if (!t->now.near && !t->first) { t->first = true; return false; }
  t->first = false;
  t->now = next;
  return true;
}

static int lean(int x, int y) { return x * x + y * y; }

void pen_summarise(struct pen_summary *s, const struct pen_sample *now) {
  s->clicks += now->button && !s->pressed;
  s->pressed = now->button;
  if (now->near && !now->tip) s->hovering++;
  if (now->tip) {
    if (!s->down) {
      s->strokes++;
      s->points = s->pressure = 0;
      s->left = s->right = now->x;
      s->top = s->bottom = now->y;
      s->tilt_x = s->tilt_y = 0;
    }
    s->drawing++;
    s->points++;
    if (now->pressure > s->pressure) s->pressure = now->pressure;
    if (now->x < s->left) s->left = now->x;
    if (now->x > s->right) s->right = now->x;
    if (now->y < s->top) s->top = now->y;
    if (now->y > s->bottom) s->bottom = now->y;
    if (lean(now->tilt_x, now->tilt_y) > lean(s->tilt_x, s->tilt_y)) { s->tilt_x = now->tilt_x; s->tilt_y = now->tilt_y; }
  }
  s->down = now->tip;
}

enum { SILENCE = 200 };

bool pen_expire(struct pen_tracker *t, uint64_t now) {
  if ((!t->now.near && !t->first) || now - t->seen < SILENCE) return false;
  return leave(t);
}

uint8_t pen_power_command(const struct pen_power *p, bool wanted, uint64_t now) {
  if (p->sure && p->running == wanted) return 0;
  if (p->failures && p->asked == wanted && now < p->retry) return 0;
  return wanted ? PEN_COMMAND_START : PEN_COMMAND_STOP;
}

void pen_power_answer(struct pen_power *p, bool wanted, bool answered, uint64_t now) {
  if (p->asked != wanted) p->failures = 0;
  p->asked = wanted;
  p->sure = answered;
  if (answered) { p->running = wanted; p->failures = 0; return; }
  uint64_t pause = PEN_RETRY_FIRST;
  for (uint32_t i = 0; i < p->failures && pause < PEN_RETRY_LAST; i++) pause *= 2;
  p->retry = now + pause;
  p->failures++;
}

static const uint32_t probe_after[PEN_PROBES] = {2000, 5000, 15000, 60000};
static uint64_t next_probe(const struct pen_rescue *r) { return r->failed + probe_after[PEN_PROBES - r->probes]; }

void pen_rescue_lost(struct pen_rescue *r, uint32_t changes, bool atOnce, uint64_t worked) {
  if (worked >= PEN_STEADY) r->tries = 0;
  r->woken = changes / 2 - atOnce;
  r->probes = 0;
}
void pen_rescue_boot(struct pen_rescue *r, uint64_t now) {
  r->probes = PEN_PROBES;
  r->failed = now;
}

bool pen_rescue_due(struct pen_rescue *r, uint32_t changes, uint64_t now) {
  if (changes & 1) return false;
  const bool woken = r->woken != changes / 2;
  bool due = false;
  r->woken = changes / 2;
  // 几次一起到期，或者正好赶上亮屏，都只试一次
  while (r->probes && now >= next_probe(r)) { r->probes--; due = true; }
  if (!woken || r->tries >= PEN_RESCUES) return due;
  r->tries++;
  return true;
}
uint32_t pen_rescue_wait(const struct pen_rescue *r, uint32_t changes, uint64_t now) {
  if ((changes & 1) || !r->probes) return 0;
  return next_probe(r) > now ? (uint32_t)(next_probe(r) - now) : 1;
}
bool pen_rescue_over(const struct pen_rescue *r) { return r->tries >= PEN_RESCUES && !r->probes; }

// 顶层集合必须是数字化仪的 Stylus（0x20），backboardd 靠它认出内置的手写笔。
// 有 Untouch 时，IOHIDEventDriver 才会生成系统要求的“父事件加一个触点”的结构。
// 倾角不在这里：这种结构的事件里它会被丢掉，由驱动另外写进事件
const uint8_t pen_descriptor[] = {
  0x05, 0x0D, 0x09, 0x20, 0xA1, 0x01,                               // 数字化仪 / Stylus，应用集合
  0x09, 0x20, 0xA1, 0x02,                                           // Stylus，逻辑集合
  0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x05,
  0x09, 0x42, 0x09, 0x32, 0x09, 0x44, 0x09, 0x45, 0x09, 0x34, 0x81, 0x02, // Tip Switch、In Range、Barrel Switch、Eraser、Untouch
  0x95, 0x03, 0x81, 0x03,
  0x95, 0x01, 0x75, 0x08, 0x26, 0xFF, 0x00, 0x05, 0x01, 0x09, 0x32, 0x81, 0x02, // Z，离屏幕的高度
  0x75, 0x10,
  0x26, LOW(PEN_WIDTH), HIGH(PEN_WIDTH), 0x09, 0x30, 0x81, 0x02,
  0x26, LOW(PEN_HEIGHT), HIGH(PEN_HEIGHT), 0x09, 0x31, 0x81, 0x02,
  0x26, LOW(PEN_PRESSURE), HIGH(PEN_PRESSURE), 0x05, 0x0D, 0x09, 0x30, 0x81, 0x02, // Tip Pressure
  0xC0, 0xC0,
};
const size_t pen_descriptor_size = sizeof pen_descriptor;

// 用法页 0xFF09 的 1 到 4 号是苹果的霍尔传感器，1 表示保护壳已合上。backboardd 用键盘类的事件接收它
const uint8_t cover_descriptor[] = {
  0x06, 0x09, 0xFF, 0x09, 0x01, 0xA1, 0x01,
  0x09, 0x01, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
  0x95, 0x07, 0x81, 0x03,
  0xC0,
};
const size_t cover_descriptor_size = sizeof cover_descriptor;

void pen_encode(const struct pen_sample *s, uint8_t r[PEN_REPORT_SIZE]) {
  r[0] = (uint8_t)(s->tip | s->near << 1 | s->button << 2 | s->eraser << 3);
  r[1] = s->distance;
  r[2] = LOW(s->x); r[3] = HIGH(s->x);
  r[4] = LOW(s->y); r[5] = HIGH(s->y);
  r[6] = LOW(s->pressure); r[7] = HIGH(s->pressure);
}

// 内核里不能用浮点数。0 到 63 度的正切，16.16 定点数
static const int32_t tangents[PEN_TILT + 1] = {
  0, 1144, 2289, 3435, 4583, 5734, 6888, 8047, 9210, 10380, 11556, 12739, 13930, 15130, 16340, 17560,
  18792, 20036, 21294, 22566, 23853, 25157, 26478, 27818, 29179, 30560, 31964, 33392, 34846, 36327, 37837, 39378,
  40951, 42560, 44205, 45889, 47615, 49385, 51202, 53070, 54991, 56970, 59009, 61113, 63287, 65536, 67865, 70279,
  72785, 75391, 78103, 80930, 83882, 86969, 90203, 93595, 97161, 100917, 104880, 109070, 113512, 118230, 123255, 128622,
};

// CORDIC：把向量 (x, y) 转到横轴上，转过的角度就是它的方向，横坐标是长度的 1.6468 倍。x 不能为负。
// 每一步都要转，正好到 0 时也一样，否则这个倍数就不固定
static int32_t rotate(int64_t *x, int64_t *y) {
  static const int32_t steps[] = {51472, 30386, 16055, 8150, 4091, 2047, 1024, 512, 256, 128, 64, 32, 16, 8, 4, 2};
  int32_t angle = 0;
  for (unsigned i = 0; i < sizeof steps / sizeof *steps; i++) {
    const int64_t dx = *y / (1 << i), dy = *x / (1 << i);
    if (*y > 0) { *x += dx; *y -= dy; angle += steps[i]; }
    else { *x -= dx; *y += dy; angle -= steps[i]; }
  }
  return angle;
}

static int32_t tangent(int degrees) {
  const int size = degrees < 0 ? -degrees : degrees;
  const int32_t t = tangents[size > PEN_TILT ? PEN_TILT : size];
  return degrees < 0 ? -t : t;
}

struct pen_direction pen_direction(int tilt_x, int tilt_y) {
  enum { PI = 205887, GAIN = 107922 };          // GAIN 是 1.6468
  struct pen_direction d = {0, 0};
  if (!tilt_x && !tilt_y) return d;
  // 屏幕的纵轴向下，方位角按纵轴向上计算
  int64_t x = tangent(tilt_x), y = -(int64_t)tangent(tilt_y);
  const bool behind = x < 0, above = y >= 0;
  if (behind) { x = -x; y = -y; }
  d.azimuth = rotate(&x, &y);
  if (behind) d.azimuth += above ? PI : -PI;
  // 此时 x 是水平方向的长度乘 GAIN，竖直方向的长度是 1
  int64_t up = GAIN, across = x;
  d.zenith = rotate(&up, &across);
  return d;
}

int32_t pen_grams(uint16_t pressure) {
  const int64_t p = pressure > PEN_PRESSURE ? PEN_PRESSURE : pressure;
  return (int32_t)(p * PEN_GRAMS * 65536 / PEN_PRESSURE);
}

int32_t pen_height(uint8_t distance) { return (int32_t)((int64_t)distance * PEN_HOVER * 65536 / PEN_DISTANCE); }

bool pen_stroke(struct pen_sample *s, int step, int steps, const uint16_t from[2], const uint16_t to[2]) {
  const int total = steps + 2 * STROKE_HOVER, drawn = step - STROKE_HOVER;
  if (step < 0 || step > total) return false;
  const int at = drawn < 0 ? 0 : drawn > steps ? steps : drawn;
  *s = (struct pen_sample){.near = step < total, .tilt_x = 30, .tilt_y = 20};
  s->x = (uint16_t)(from[0] + (to[0] - from[0]) * at / steps);
  s->y = (uint16_t)(from[1] + (to[1] - from[1]) * at / steps);
  s->tip = drawn >= 0 && drawn < steps;
  if (s->tip) s->pressure = (uint16_t)(200 + 3600 * (at < steps / 2 ? at : steps - at) / (steps / 2 + 1));
  else s->distance = (uint8_t)(10 * (drawn < 0 ? -drawn : drawn - steps));
  return true;
}

enum { STEADY = 40 };

bool cover_update(struct cover_tracker *t, bool closed, uint64_t now) {
  if (closed != t->candidate) { t->candidate = closed; t->since = now; return false; }
  if (closed == t->closed || now - t->since < STEADY) return false;
  t->closed = closed;
  return true;
}
