// GLINK：先逐字节核对命令，再让两份实现互相收发随机长度的消息
#include "../DspWords.h"
#include "../Glink.h"
#include "check.h"

enum { ring = 4096 };
struct wire { uint32_t descriptor[4], first[ring / 4], second[ring / 4]; };   // 位置：我们写到、我们读到……见 item 478
struct side {
  struct glink g;
  unsigned kicks, messages, offers;
  char offered[8][GLINK_NAME];
  uint8_t last[65536];
  size_t lastSize;
  int lastChannel;
  void *owned[256];
  unsigned ownedCount;
  uint32_t sum;
};
static void kick(void *c) { ((struct side *)c)->kicks++; }
static void *allocate(void *c, size_t bytes) {
  struct side *s = c;
  CHECK(s->ownedCount < 256);
  return s->owned[s->ownedCount++] = malloc(bytes);
}
static void offered(void *c, const char *name) { struct side *s = c; if (s->offers < 8) strcpy(s->offered[s->offers], name); s->offers++; }
static void receive(void *c, int channel, const uint8_t *data, size_t size) {
  struct side *s = c;
  s->messages++;
  s->lastChannel = channel;
  s->lastSize = size;
  CHECK(size <= sizeof s->last);
  memcpy(s->last, data, size);
  for (size_t i = 0; i < size; i++) s->sum = s->sum * 31 + data[i];
}
static struct side *side(volatile uint32_t *out, volatile uint32_t *outHead, volatile uint32_t *outTail, volatile uint32_t *in, volatile uint32_t *inHead, volatile uint32_t *inTail) {
  struct side *s = calloc(1, sizeof *s);
  s->g.out = (struct glink_pipe){out, outHead, outTail, ring};
  s->g.in = (struct glink_pipe){in, inHead, inTail, ring};
  s->g.events = (struct glink_events){s, kick, allocate, offered, receive};
  return s;
}
static void drop(struct side *s) { for (unsigned i = 0; i < s->ownedCount; i++) free(s->owned[i]); free(s); }

// ---- 逐字节 ----

static struct wire w;
static uint32_t shown;      // 已经核对到的位置
static void expect(const char *what, const uint8_t *bytes, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    const uint32_t at = (shown + i) % ring;
    const uint8_t have = (uint8_t)(w.first[at / 4] >> 8 * (at & 3));
    if (have != bytes[i]) { fprintf(stderr, "%s: byte %u is %02x, not %02x\n", what, i, have, bytes[i]); exit(1); }
  }
  shown = (shown + count) % ring;
  CHECK(w.descriptor[1] == shown);
  w.descriptor[0] = shown;
}
static void feed(const uint8_t *bytes, uint32_t count) {
  CHECK(count % 8 == 0);
  uint32_t at = w.descriptor[3];
  for (uint32_t i = 0; i < count; i += 4) { w.second[at / 4] = dsp_get32(bytes + i); at = (at + 4) % ring; }
  w.descriptor[3] = at;
}
#define EXPECT(what, ...) do { const uint8_t b[] = {__VA_ARGS__}; expect(what, b, sizeof b); } while (0)
#define FEED(...) do { const uint8_t b[] = {__VA_ARGS__}; feed(b, sizeof b); glink_poll(&s->g); } while (0)
static struct side *fresh(void) {
  memset(&w, 0, sizeof w);
  w.descriptor[0] = w.descriptor[1] = shown = ring - 16;     // 让前几条命令跨过末尾
  struct side *s = side(w.first, &w.descriptor[1], &w.descriptor[0], w.second, &w.descriptor[3], &w.descriptor[2]);
  glink_begin(&s->g);
  EXPECT("version", 0, 0, 1, 0, 1, 0, 0, 0);
  return s;
}
static void bytes(void) {
  struct side *s = fresh();
  const struct glink_need need[] = {{16, 2}};
  const int channel = glink_open(&s->g, "IPCRTR", need, 1);
  CHECK(channel == 0 && w.descriptor[1] == shown);           // 对方应答版本之前不打开
  FEED(0, 0, 1, 0, 7, 0, 0, 0);
  EXPECT("version answer, open", 1, 0, 1, 0, 1, 0, 0, 0, 2, 0, 1, 0, 7, 0, 0, 0, 'I', 'P', 'C', 'R', 'T', 'R', 0, 0);
  FEED(1, 0, 1, 0, 1, 0, 0, 0);
  FEED(2, 0, 9, 0, 7, 0, 0, 0, 'I', 'P', 'C', 'R', 'T', 'R', 0, 0);
  EXPECT("open answer", 4, 0, 9, 0, 0, 0, 0, 0);
  CHECK(!glink_ready(&s->g, channel) && s->offers == 1 && !strcmp(s->offered[0], "IPCRTR"));
  FEED(4, 0, 1, 0, 0, 0, 0, 0);
  CHECK(glink_ready(&s->g, channel));
  EXPECT("intents", 5, 0, 1, 0, 1, 0, 0, 0, 16, 0, 0, 0, 1, 0, 0, 0, 5, 0, 1, 0, 1, 0, 0, 0, 16, 0, 0, 0, 2, 0, 0, 0);
  // 收：第 2 个缓冲区，分两段
  FEED(9, 0, 9, 0, 2, 0, 0, 0, 8, 0, 0, 0, 3, 0, 0, 0, 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h');
  CHECK(!s->messages);
  FEED(12, 0, 9, 0, 2, 0, 0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 'i', 'j', 'k', 0xee, 0xee, 0xee, 0xee, 0xee);
  CHECK(s->messages == 1 && s->lastSize == 11 && !memcmp(s->last, "abcdefghijk", 11));
  EXPECT("done", 14, 0, 1, 0, 2, 0, 0, 0);
  // 发：没有缓冲区时先要一个
  struct glink_send send = {(const uint8_t *)"hello", 5, 0, 0, 0};
  CHECK(glink_send_some(&s->g, channel, &send) == 0);
  EXPECT("ask", 7, 0, 1, 0, 5, 0, 0, 0);
  CHECK(glink_send_some(&s->g, channel, &send) == 0 && w.descriptor[1] == shown);
  FEED(8, 0, 9, 0, 1, 0, 0, 0, 5, 0, 9, 0, 2, 0, 0, 0, 64, 0, 0, 0, 40, 0, 0, 0, 5, 0, 0, 0, 41, 0, 0, 0);
  CHECK(glink_send_some(&s->g, channel, &send) == 1);        // 选小的那个
  EXPECT("data", 9, 0, 1, 0, 41, 0, 0, 0, 5, 0, 0, 0, 0, 0, 0, 0, 'h', 'e', 'l', 'l', 'o', 0, 0, 0);
  FEED(14, 0, 9, 0, 41, 0, 0, 0, 13, 0, 0, 0, 0, 0, 0, 0);
  send = (struct glink_send){(const uint8_t *)"12345", 5, 0, 0, 0};
  CHECK(glink_send_some(&s->g, channel, &send) == 1);
  EXPECT("reused", 9, 0, 1, 0, 41, 0, 0, 0, 5, 0, 0, 0, 0, 0, 0, 0, '1', '2', '3', '4', '5', 0, 0, 0);
  FEED(6, 0, 9, 0, 41, 0, 0, 0);
  // 对方拒绝给更大的缓冲区
  static uint8_t large[100];
  send = (struct glink_send){large, 100, 0, 0, 0};
  CHECK(glink_send_some(&s->g, channel, &send) == 0);
  EXPECT("ask more", 7, 0, 1, 0, 100, 0, 0, 0);
  FEED(8, 0, 9, 0, 0, 0, 0, 0);
  CHECK(glink_send_some(&s->g, channel, &send) == -1);
  // 对方要我们再给一个
  FEED(7, 0, 9, 0, 32, 0, 0, 0);
  EXPECT("one more", 5, 0, 1, 0, 1, 0, 0, 0, 32, 0, 0, 0, 3, 0, 0, 0, 8, 0, 1, 0, 1, 0, 0, 0);
  // 关闭后再打开，不重复分配
  const unsigned owned = s->ownedCount;
  FEED(3, 0, 9, 0, 0, 0, 0, 0);
  EXPECT("close answer", 11, 0, 9, 0, 0, 0, 0, 0);
  CHECK(!glink_ready(&s->g, channel));
  FEED(2, 0, 10, 0, 7, 0, 0, 0, 'I', 'P', 'C', 'R', 'T', 'R', 0, 0, 4, 0, 1, 0, 0, 0, 0, 0);
  CHECK(glink_ready(&s->g, channel) && s->ownedCount == owned);
  drop(s);
}
static void refuse(void) {
  // 数据比登记的缓冲区长
  struct side *s = fresh();
  const struct glink_need need[] = {{8, 1}};
  glink_open(&s->g, "x", need, 1);
  FEED(0, 0, 1, 0, 1, 0, 0, 0, 2, 0, 1, 0, 2, 0, 0, 0, 'x', 0, 0, 0, 0, 0, 0, 0, 4, 0, 1, 0, 0, 0, 0, 0);
  FEED(9, 0, 1, 0, 9, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
  CHECK(!s->g.broken && s->g.dropped == 1);                  // 没有登记过的缓冲区
  FEED(9, 0, 1, 0, 1, 0, 0, 0, 4, 0, 0, 0, 5, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
  CHECK(s->g.broken == GLINK_BAD_LENGTH);
  drop(s);
  s = fresh();
  w.descriptor[3] = ring;
  glink_poll(&s->g);
  CHECK(s->g.broken == GLINK_BAD_POSITION);
  drop(s);
  s = fresh();
  FEED(2, 0, 1, 0, 0xff, 0xff, 0xff, 0xff);
  CHECK(s->g.broken == GLINK_BAD_LENGTH);
  drop(s);
  // 对方不读时，命令先排队，之后不丢
  s = fresh();
  FEED(0, 0, 1, 0, 1, 0, 0, 0);
  for (unsigned i = 0; i < 560; i++) FEED(0, 0, 1, 0, 1, 0, 0, 0);
  CHECK(!s->g.broken && s->g.queueCount);
  unsigned answers = 0;
  while (w.descriptor[0] != w.descriptor[1]) {
    CHECK((w.first[w.descriptor[0] / 4] & 0xffff) == 1);
    answers++;
    w.descriptor[0] = (w.descriptor[0] + 8) % ring;
    glink_poll(&s->g);
  }
  CHECK(answers == 561 && !s->g.queueCount);
  drop(s);
}

// ---- 两份实现互相收发 ----

static uint32_t seed = 1;
static uint32_t next(void) { seed = seed * 1103515245u + 12345u; return seed >> 8; }
static void pair(void) {
  static struct wire p;
  memset(&p, 0, sizeof p);
  struct side *a = side(p.first, &p.descriptor[1], &p.descriptor[0], p.second, &p.descriptor[3], &p.descriptor[2]);
  struct side *b = side(p.second, &p.descriptor[3], &p.descriptor[2], p.first, &p.descriptor[1], &p.descriptor[0]);
  const struct glink_need need[] = {{0x40, 4}, {0x800, 2}, {0x4400, 1}};
  glink_begin(&a->g);
  const int early = glink_open(&a->g, "first", need, 3);
  glink_begin(&b->g);
  for (int i = 0; i < 4; i++) { glink_poll(&a->g); glink_poll(&b->g); }
  CHECK(b->offers == 1 && !strcmp(b->offered[0], "first") && !glink_ready(&a->g, early));
  const int late = glink_open(&b->g, "first", need, 3), other = glink_open(&b->g, "second", need, 2);
  for (int i = 0; i < 4; i++) { glink_poll(&a->g); glink_poll(&b->g); }
  CHECK(glink_ready(&a->g, early) && glink_ready(&b->g, late) && !glink_ready(&b->g, other));
  const int answer = glink_open(&a->g, "second", need, 2);
  for (int i = 0; i < 4; i++) { glink_poll(&a->g); glink_poll(&b->g); }
  CHECK(glink_ready(&a->g, answer) && glink_ready(&b->g, other));
  static uint8_t data[2][20000];
  struct glink_send send[2] = {{0}};
  struct side *sides[2] = {a, b};
  const int channels[2][2] = {{early, answer}, {late, other}};
  int channel[2];
  uint32_t sums[2] = {0}, sent[2] = {0}, rooms = 0;
  for (unsigned round = 0; round < 200000 && (sent[0] < 3000 || sent[1] < 3000); round++) {
    const unsigned i = next() & 1;
    if (next() % 3) glink_poll(&sides[i]->g);
    if (!send[i].data) {
      if (sent[i] == 3000) continue;
      channel[i] = channels[i][next() & 1];
      const uint32_t size = 1 + next() % (next() % 8 ? 200 : 20000);
      for (uint32_t k = 0; k < size; k++) data[i][k] = (uint8_t)next();
      send[i] = (struct glink_send){data[i], size, 0, 0, 0};
    }
    // 说现在放得下时，一次就能发完
    const int room = send[i].size <= 8192 && !send[i].started && glink_room(&sides[i]->g, channel[i], send[i].size);
    rooms += (uint32_t)room;
    const int result = glink_send_some(&sides[i]->g, channel[i], &send[i]);
    CHECK(result >= 0 && (result || !room));
    if (!result) continue;
    for (uint32_t k = 0; k < send[i].size; k++) sums[i] = sums[i] * 31 + data[i][k];
    sent[i]++;
    send[i].data = NULL;
  }
  for (int i = 0; i < 8; i++) { glink_poll(&a->g); glink_poll(&b->g); }
  CHECK(rooms > 1000 && sent[0] == 3000 && sent[1] == 3000 && a->messages == 3000 && b->messages == 3000);
  CHECK(b->sum == sums[0] && a->sum == sums[1]);
  CHECK(a->g.channels[early].returned + a->g.channels[answer].returned == 3000 && a->g.channels[early].received + a->g.channels[answer].received == 3000);
  CHECK(a->g.commandsIn == b->g.commandsOut && b->g.commandsIn == a->g.commandsOut);
  CHECK(!a->g.broken && !b->g.broken && !a->g.dropped && !b->g.dropped);
  drop(a); drop(b);
}

int main(void) { bytes(); refuse(); pair(); PASS("glink"); }
