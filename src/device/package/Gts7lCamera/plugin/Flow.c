#include "Flow.h"

static const uint64_t second = 1000000000ull;
enum { SENSOR_RATE = 30, LOST_SECONDS = 3 };     // 内核自己会重启接收端，给它留出时间

void photos_open(struct photos *p) { *p = (struct photos){.open = true}; }

bool photo_wanted(struct photos *p, uint64_t now) {
  if (!p->open) return false;
  if (!p->waiting++) p->since = now;
  return true;
}

enum photo_step photo_tried(struct photos *p, uint64_t now, bool delivered) {
  if (!p->waiting || (!delivered && now - p->since < PHOTO_PATIENCE_MS * 1000000ull)) return PHOTO_AGAIN;
  p->waiting--;
  p->since = now;                                // 排在后面的从现在算起
  return delivered ? PHOTO_DONE : PHOTO_FAILED;
}

uint32_t photos_close(struct photos *p) {
  const uint32_t left = p->waiting;
  *p = (struct photos){0};
  return left;
}

bool feed_over(uint64_t *last, uint64_t now, enum feed what) {
  if (what == FEED_FRAME) *last = now;
  return what == FEED_BROKEN || now - *last > LOST_SECONDS * second;
}

bool pace_take(struct pace *p, uint64_t at, uint32_t rate) {
  if (!rate || rate >= SENSOR_RATE) { p->next = 0; return true; }
  const uint64_t step = second / rate, slack = second / SENSOR_RATE / 4;
  if (p->next && at + slack < p->next) return false;
  p->next = p->next && at < p->next + step ? p->next + step : at + step;         // 隔了很久之后重新开始计，不补以前的
  return true;
}

void meter_add(struct meter *m, uint64_t at, uint32_t sequence) {
  if (m->last && sequence > m->sequence && at > m->last) {
    const uint64_t period = (at - m->last) / (sequence - m->sequence);
    m->period = m->period ? (3 * m->period + period) / 4 : period;
  }
  m->last = at;
  m->sequence = sequence;
}

void rhythm_add(struct rhythm *r, int64_t at) {
  const int64_t d = at - r->last;
  const bool first = !r->begun;
  r->begun = true;
  r->last = at;
  if (first || d <= 0) return;
  if (!r->step) { r->step = d; return; }
  if (r->doubt) {
    const int64_t doubt = r->doubt, apart = d > doubt ? d - doubt : doubt - d;
    r->doubt = 0;
    if (4 * apart < doubt) { r->step = d; return; }
    r->missing += (uint32_t)((doubt + r->step / 2) / r->step) - 1;
  }
  if (2 * d > 3 * r->step) r->doubt = d;
  else if (4 * d < 3 * r->step) r->step = d;
  else r->step += (d - r->step) / 8;
}
