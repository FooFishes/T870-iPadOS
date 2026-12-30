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

// 间隔 between 里面，按 step 一张算，中间还应该有几张
static uint32_t gap(int64_t between, int64_t step) { const int64_t n = (between + step / 2) / step; return n > 1 ? (uint32_t)(n - 1) : 0; }

enum { FRAME = 1024, WATCH = 3 };
// 又过了 between，本来应该是 frames 帧。平时每帧减去一点（ease），时钟和帧期的误差就不会越积越多；比记着的还早，说明以前的都晚了，重新从这里算
static void lateness_add(struct lateness *l, uint64_t between, uint32_t frames, uint32_t period, uint32_t ease) {
  const int64_t now = l->now + (int64_t)(between * FRAME / period) - (int64_t)frames * (FRAME + ease);
  l->now = now < 0 ? 0 : now > INT32_MAX ? INT32_MAX : (int32_t)now;
  if (l->now > l->most) l->most = l->now;
}
static uint32_t whole_frames(const struct lateness *l) { return ((uint32_t)l->most + FRAME / 4) / FRAME; }        // 晚了四分之三帧以上才算一帧
static void settle(struct supply *s, bool ended) {
  const uint32_t absent = whole_frames(&s->by_most), possible = whole_frames(&s->by_least);
  if (!possible) s->uneven++;
  if (!ended) s->absent += absent;
  s->unclear += ended ? possible : possible > absent ? possible - absent : 0;
  s->by_least = s->by_most = (struct lateness){0};
  s->watching = 0;
}

void supply_add(struct supply *s, uint64_t at, uint32_t sequence, uint32_t least, uint32_t most) {
  if (!s->last) s->first = sequence ? sequence - 1 : 0;
  else if (sequence > s->sequence && at > s->last) {
    // 前一帧的长短决定这个间隔，而它生效得可能比内核以为的还晚，所以前一次的范围也算
    const uint32_t shortest = least < s->least ? least : s->least, longest = most > s->most ? most : s->most, frames = sequence - s->sequence,
                   ease = s->watching ? 0 : FRAME / 32;
    s->unread += frames - 1;
    if (shortest) {
      lateness_add(&s->by_least, at - s->last, frames, shortest, ease);
      lateness_add(&s->by_most, at - s->last, frames, longest, ease);
      if (4 * s->by_least.now <= FRAME) {
        s->uneven += s->watching != 0;
        s->watching = 0;
        s->by_least.most = s->by_most.most = 0;
      } else if (!s->watching) s->watching = WATCH;
      else if (!--s->watching) settle(s, false);
    }
  }
  s->last = at;
  s->sequence = sequence;
  s->least = least;
  s->most = most;
}
void supply_end(struct supply *s) { if (s->watching) settle(s, true); }

// 按缺了画面算，间隔 d 里缺几张。帧率一次最多慢到一半左右，所以在两倍附近才要看是不是整数倍，不是就一定是帧率变了
static uint32_t whole(int64_t d, int64_t base) {
  const int64_t apart = d > 2 * base ? d - 2 * base : 2 * base - d;
  return base && (2 * d >= 5 * base || 4 * apart <= base) ? gap(d, base) : 0;
}
uint32_t rhythm_tail(const struct rhythm *r) {
  const uint32_t now = r->doubt ? gap(r->doubt, r->step) : 0, before = r->doubt ? whole(r->doubt, r->base) : 0;
  return before > now ? before : now;
}

void rhythm_add(struct rhythm *r, int64_t at) {
  const int64_t d = at - r->last;
  const bool first = !r->begun;
  r->begun = true;
  r->last = at;
  if (first || d <= 0) return;
  // 传感器最快 30 帧。第一个间隔更短时只是到得早了，不能拿来当帧期
  if (!r->step) { const int64_t fastest = 1000 * (int64_t)second / RATE_MOST; r->step = d > fastest ? d : fastest; return; }
  if (r->brief) {
    const int64_t both = r->brief + d;
    const bool even = 4 * (d > r->brief ? d - r->brief : r->brief - d) < r->brief;
    r->brief = 0;
    if (2 * both < 3 * r->step) { r->step = both / 2; r->uneven += !even; return; }        // 平均下来也短：帧率变高了，或者第一个间隔正好长了
    if (4 * both < 9 * r->step) { r->uneven++; return; }
  }
  if (r->doubt) {
    if (4 * (r->doubt + d) < 9 * (r->base ? r->base : r->step)) { r->doubt = 0; r->uneven++; return; }
    const int64_t doubt = r->doubt, apart = d > doubt ? d - doubt : doubt - d;
    r->doubt = 0;
    if (4 * apart < doubt) {
      if (!r->base && whole(d, r->step)) r->base = r->step;
      r->unclear += whole(doubt, r->base) + whole(d, r->base);
      r->step = d;
      return;
    }
    const uint32_t sure = gap(doubt, r->step), possible = whole(doubt, r->base);
    r->missing += sure;
    if (possible > sure) r->unclear += possible - sure;
  }
  if (2 * d > 3 * r->step) { r->doubt = d; return; }
  if (4 * d >= 3 * r->step) r->step += (d - r->step) / 8;
  else if (4 * d < 5 * r->base) {                // 恢复了。原来的间隔是多次平均的，比这一次的准
    r->step = r->base + (d - r->base) / 8;
    r->base = 0;
  } else if (r->base) r->step = d;
  else { r->brief = d; return; }
  r->unclear += whole(d, r->base);
}
