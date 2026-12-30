// 编译：gcc dsp_queue_test.c ../MessageQueue.c
#include "../MessageQueue.h"
#include "check.h"

struct item { struct message m; uint32_t number; };
static unsigned live;
static struct message *make(enum message_kind kind, unsigned source, uint32_t number, uint32_t bytes, uint64_t now) {
  struct item *i = calloc(1, sizeof *i);
  *i = (struct item){{.arrived = now, .bytes = bytes, .kind = (uint8_t)kind, .source = (uint8_t)source}, number};
  live++;
  return &i->m;
}
static unsigned throwAway(struct message *m) {
  unsigned count = 0;
  for (struct message *next; m; m = next) { next = m->next; free(m); live--; count++; }
  return count;
}
static uint32_t number(const struct message *m) { return ((const struct item *)(const void *)m)->number; }
// 取出一条，核对它是哪一条、前面缺了几条
#define TAKE(kindWanted, numberWanted, missedWanted) do { \
  struct message *m = message_take(&q, 100); \
  CHECK(m && m->kind == (kindWanted) && number(m) == (numberWanted) && m->missed == (missedWanted)); \
  throwAway(m); \
} while (0)

static void order(void) {
  struct message_queue q = {0};
  CHECK(!message_take(&q, 1) && !message_oldest(&q, 5));
  CHECK(!message_put(&q, make(MESSAGE_ORDERED, 1, 1, 100, 10)) && !message_put(&q, make(MESSAGE_KEPT, 1, 2, 100, 20)) && !message_put(&q, make(MESSAGE_CONTROL, 1, 3, 100, 30)));
  CHECK(!message_put(&q, make(MESSAGE_CONTROL, 2, 4, 100, 40)) && !message_put(&q, make(MESSAGE_ORDERED, 2, 5, 100, 50)));
  CHECK(q.count == 5 && q.bytes == 500 && q.loose == 200 && message_oldest(&q, 100) == 90);
  TAKE(MESSAGE_CONTROL, 3, 0); TAKE(MESSAGE_CONTROL, 4, 0); TAKE(MESSAGE_ORDERED, 1, 0); TAKE(MESSAGE_KEPT, 2, 0); TAKE(MESSAGE_ORDERED, 5, 0);
  CHECK(!q.count && !q.bytes && !q.loose && q.most == 500 && q.longest == 90 && !q.lost);
}
// 光线：换成最新的，站在原来的位置上，不影响别的来源
static void latest(void) {
  struct message_queue q = {0};
  message_put(&q, make(MESSAGE_LATEST, 3, 1, 100, 1));
  message_put(&q, make(MESSAGE_ORDERED, 1, 2, 100, 2));
  message_put(&q, make(MESSAGE_LATEST, 4, 3, 100, 3));
  for (uint32_t i = 10; i < 1000; i++) CHECK(throwAway(message_put(&q, make(MESSAGE_LATEST, i & 1 ? 3 : 4, i, 120, i))) == 1);
  CHECK(q.count == 3 && q.bytes == 340 && q.merged == 990 && !q.lost);
  TAKE(MESSAGE_LATEST, 999, 0); TAKE(MESSAGE_ORDERED, 2, 0); TAKE(MESSAGE_LATEST, 998, 0);
  message_put(&q, make(MESSAGE_LATEST, 3, 7, 100, 1));
  TAKE(MESSAGE_LATEST, 7, 0);
  CHECK(!q.count);
}
// 主人停住：样本占的内存有上限，丢的是最老的，各个来源的缺口分开数；别的一条不少
static void overflow(void) {
  struct message_queue q = {0};
  uint32_t gone = 0, last[3] = {0}, taken[3] = {0}, missed[3] = {0}, kept = 0, control = 0;
  for (uint32_t i = 1; i <= 3000; i++) {
    gone += throwAway(message_put(&q, make(MESSAGE_ORDERED, i % 3, i, 200, i)));
    if (i % 10 == 0) CHECK(!message_put(&q, make(MESSAGE_KEPT, 1, i, 300, i)));
    if (i % 10 == 5) CHECK(!message_put(&q, make(MESSAGE_CONTROL, 0, i, 300, i)));
    CHECK(q.loose <= MESSAGE_LIMIT);
  }
  CHECK(gone == 3000 - MESSAGE_LIMIT / 200 && q.lost == gone && q.count == 3600 - gone);
  for (struct message *m; (m = message_take(&q, 5000));) {
    if (m->kind == MESSAGE_CONTROL) { CHECK(number(m) > control && !m->missed && !taken[0]); control = number(m); }
    else if (m->kind == MESSAGE_KEPT) { CHECK(number(m) == kept + 10); kept += 10; missed[1] += m->missed; }
    else {
      const unsigned s = m->source;
      CHECK(number(m) > last[s] && number(m) % 3 == s);
      last[s] = number(m);
      taken[s]++;
      missed[s] += m->missed;
    }
    throwAway(m);
  }
  CHECK(kept == 3000 && control == 2995);
  for (unsigned s = 0; s < 3; s++) CHECK(taken[s] + missed[s] == 1000 && last[s] > 2997);
  CHECK(!q.bytes && !q.loose && !q.control.last && !q.others.last);
}
// 任意的次序：数目始终对得上，没有泄漏（由 AddressSanitizer 检查）
static void anything(void) {
  struct message_queue q = {0};
  uint32_t seed = 3;
  for (int i = 0; i < 200000; i++) {
    seed = seed * 1103515245 + 12345;
    const uint32_t dice = seed >> 16;
    if (dice % 5 < 3) throwAway(message_put(&q, make((enum message_kind)(dice >> 3 & 3), dice >> 5 & 7, (uint32_t)i, 1 + (dice >> 8 & 127) * 60, (uint64_t)i)));
    else throwAway(message_take(&q, (uint64_t)i));
    CHECK(q.count == live && (q.count != 0) == (q.bytes != 0));
    if (i % 1000 == 0) while (q.count) throwAway(message_take(&q, (uint64_t)i));
  }
  while (q.count) throwAway(message_take(&q, 0));
  CHECK(!live && !q.bytes && !q.loose);
}

int main(void) { order(); latest(); overflow(); anything(); PASS("queue"); }
