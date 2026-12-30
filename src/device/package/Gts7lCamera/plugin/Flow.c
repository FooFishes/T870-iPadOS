#include "Flow.h"

static const uint64_t second = 1000000000ull;
enum { LOST_SECONDS = 3 };                       // 内核自己会重启接收端，给它留出时间

void photos_open(struct photos *p) {
  p->open = true;
  p->busy = false;                               // 上一次采集取走的还没有了结也不要紧，它的 round 不同
  p->round++;
}
void photos_close(struct photos *p) { p->open = false; }

bool photo_wanted(struct photos *p, uint64_t now, uint32_t *number) {
  *number = ++p->number;
  if (!p->open || p->waiting + p->busy >= PHOTO_QUEUE) return false;
  p->queue[p->waiting++] = (struct photo){now + PHOTO_PATIENCE_MS * 1000000ull, p->number, p->round};
  return true;
}

static struct photo first(struct photos *p) {
  const struct photo taken = p->queue[0];
  p->waiting--;
  for (uint32_t i = 0; i < p->waiting; i++) p->queue[i] = p->queue[i + 1];
  return taken;
}

bool photo_expired(struct photos *p, uint32_t *number, uint64_t now) {
  if (!p->waiting || (p->open && p->queue[0].round == p->round && now < p->queue[0].deadline)) return false;
  *number = first(p).number;
  return true;
}

enum photo_next photo_take(struct photos *p, struct photo *taken, uint64_t now) {
  if (!p->open || p->busy || !p->waiting) return PHOTO_NONE;
  *taken = first(p);
  if (now >= taken->deadline) return PHOTO_LATE;
  p->busy = true;
  return PHOTO_TAKEN;
}

enum photo_step photo_tried(struct photos *p, const struct photo *taken, uint64_t now, bool delivered) {
  const bool current = p->open && taken->round == p->round;
  if (taken->round == p->round) p->busy = false;
  if (delivered) return PHOTO_DONE;
  if (!current || now >= taken->deadline) return PHOTO_FAILED;
  for (uint32_t i = p->waiting++; i; i--) p->queue[i] = p->queue[i - 1];         // 放回最前面，位置一直给它留着
  p->queue[0] = *taken;
  return PHOTO_AGAIN;
}

bool feed_over(uint64_t *last, uint64_t now, enum feed what) {
  if (what == FEED_FRAME) *last = now;
  return what == FEED_BROKEN || now - *last > LOST_SECONDS * second;
}

uint32_t source_rate(uint32_t rate) {
  if (!rate || rate >= RATE_MOST) return RATE_MOST;
  return rate * ((RATE_LEAST + rate - 1) / rate);
}

bool pace_take(struct pace *p, uint64_t at, uint32_t rate) {
  const uint32_t source = source_rate(rate);
  const uint64_t step = 1000 * second / (rate && rate < source ? rate : source), half = 500 * second / source;
  if (p->last && at + half < p->last + step) return false;
  p->last = at;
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

static uint32_t gap(int64_t between, int64_t step) { return (uint32_t)((between + step / 2) / step) - 1; }
uint32_t rhythm_tail(const struct rhythm *r) { return r->doubt ? gap(r->doubt, r->step) : 0; }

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
    r->missing += gap(doubt, r->step);
  }
  if (2 * d > 3 * r->step) r->doubt = d;
  else if (4 * d < 3 * r->step) r->step = d;
  else r->step += (d - r->step) / 8;
}
