// AudioRing.c 的测试
#include "../AudioRing.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_clock(uint64_t ticks)
{
  struct audio_clock clock = {123456789, ticks};
  uint64_t before = 0;
  for (uint64_t wrap = 0; wrap < 100000; wrap += wrap < 1000 ? 1 : 997) {
    uint64_t time = audio_wrap_time(&clock, wrap);
    double exact = 123456789.0 + (double)wrap * 8192 / 48000 * (double)ticks;
    assert(fabs((double)time - exact) < 2);
    assert(wrap == 0 || time > before);
    assert(audio_wraps(&clock, time) == wrap);
    assert(wrap == 0 || audio_wraps(&clock, time - 1) == wrap - 1);
    before = time;
  }
  assert(audio_frames(&clock, 0) == 0);
  assert(audio_frames(&clock, clock.start + ticks) == 48000);
  // 运行一年也不溢出
  uint64_t year = 365ull * 86400;
  assert(audio_frames(&clock, clock.start + year * ticks) == year * 48000);
}

static void test_tone(void)
{
  static int16_t ring[AUDIO_RING_FRAMES];
  audio_fill_tone(ring, 8000);
  double worst = 0;
  for (uint32_t i = 0; i < AUDIO_RING_FRAMES; i++) {
    double exact = 8000 * sin(2 * M_PI * AUDIO_TONE_CYCLES * i / AUDIO_RING_FRAMES);
    double off = fabs(ring[i] - exact);
    if (off > worst) worst = off;
  }
  printf("测试音最大误差 %.2f / 8000\n", worst);
  assert(worst < 3);
  assert(audio_peak(ring, AUDIO_RING_FRAMES) <= 8001 && audio_peak(ring, AUDIO_RING_FRAMES) > 7990);
}

static void test_write(void)
{
  // 主麦克风从 1 数到 1000，副麦克风是负数，不应当出现
  static int16_t ring[AUDIO_RING_FRAMES], source[1000 * AUDIO_CHANNELS];
  for (int i = 0; i < 1000; i++) { source[2 * i] = (int16_t)(i + 1); source[2 * i + 1] = (int16_t)-i; }
  audio_ring_write(ring, 3ull * AUDIO_RING_FRAMES - 400, source, 1000);
  assert(ring[AUDIO_RING_FRAMES - 400] == 1 && ring[AUDIO_RING_FRAMES - 401] == 0);
  assert(ring[0] == 401 && ring[599] == 1000 && ring[600] == 0);
  audio_ring_write(ring, AUDIO_RING_FRAMES - 400, NULL, 1000);
  assert(audio_peak(ring, AUDIO_RING_FRAMES) == 0);
  int16_t low = INT16_MIN;
  assert(audio_peak(&low, 1) == 32768);
}

// ---- 断流 ----
//
// 模拟录音的三方：ADSP 每 480 帧送来一段，驱动写进环里，系统按时钟读走。每个采样里写着它是第几帧录下的，
// 分在两个环里（低 15 位、其余各位加 1），所以读出来能知道是不是旧声音。环里是 0 就是静音
enum { PERIOD = 480, READ = 1024, OFFSET = AUDIO_READ_BEHIND, TICK = 480, BUFFERS = 8, STEP = 48, FREEZE = 24000 };   // TICK 同 Gts7lAudio.cpp
// 系统每次读多少帧（实测 1024），什么时候写下它读到哪里
enum pointer { AFTER, BEFORE, START, NEVER, FROZEN, BEHIND };     // 读完以后；动手之前，过一会儿才读；写的是这一段的开头；从来不写；写了半秒就不再写；一直写，但是少写 4096 帧
struct reader { unsigned size; enum pointer pointer; };
static const struct reader usual = {READ, AFTER};
// 定时器每次隔多久来，在 least 和 most 之间
struct timer { unsigned least, most; };
static const struct timer prompt = {TICK, TICK};
struct stall { uint64_t from, length; bool lost; };       // lost：ADSP 停了，没有录下；否则只是驱动没有及时来取
struct heard { uint64_t old, early, silent, sound, breaks; };
struct recording {
  struct audio_feed feed[2];
  int16_t ring[2][AUDIO_RING_FRAMES];
  uint64_t before;                                       // 上一个有声音的帧里写着的编号
  uint64_t client;                                       // 系统写在引擎状态里的位置
};

static void put(struct recording *r, uint64_t now, uint64_t captured, uint32_t count)
{
  static int16_t part[2][PERIOD * AUDIO_CHANNELS];
  for (uint32_t i = 0; i < count; i++) {
    part[0][2 * i] = (int16_t)((captured + i) & 0x7fff);
    part[1][2 * i] = (int16_t)(((captured + i) >> 15) + 1);
  }
  for (int k = 0; k < 2; k++) audio_feed_write(&r->feed[k], r->ring[k], now, r->client, part[k], count);
}

// 读出 [from, from + size)。录下的时间与读到的位置相差超过一段加上容许的误差，就是旧声音，或者放早了的新声音
static void take(struct recording *r, uint64_t from, unsigned size, struct heard *h)
{
  for (uint64_t f = from; f < from + size; f++) {
    uint32_t at = (uint32_t)(f % AUDIO_RING_FRAMES);
    if (!r->ring[1][at]) { h->silent++; continue; }
    uint64_t captured = (uint64_t)(r->ring[1][at] - 1) << 15 | (uint16_t)r->ring[0][at];
    if (captured + PERIOD + AUDIO_FEED_SLACK < f) h->old++;
    else if (captured > f + PERIOD + AUDIO_FEED_SLACK) h->early++;
    else h->sound++;
    if (captured != r->before + 1) h->breaks++;
    r->before = captured;
  }
}

// 录 length 帧，途中断流几次
static struct heard record(struct recording *r, uint64_t length, const struct stall *stalls, unsigned count, struct timer timer, struct reader reader)
{
  struct heard h = {0};
  uint64_t captured = 0, made = 0, waiting[BUFFERS], room = 0;     // 正在录的一段从哪里开始；做好了还没有取走的
  uint64_t tick = 0, reading = 0, from = 0;                        // 定时器下一次什么时候来；系统什么时候动手读，从哪里开始
  uint32_t seed = 7;
  r->client = 0;
  for (int k = 0; k < 2; k++) audio_feed_start(&r->feed[k], r->ring[k]);
  for (uint64_t now = 0; now < length; now += STEP) {
    bool lost = false, blocked = false;
    for (unsigned i = 0; i < count; i++) {
      if (now < stalls[i].from || now >= stalls[i].from + stalls[i].length) continue;
      if (stalls[i].lost) lost = true; else blocked = true;
    }
    // 缓冲区都满了，或者停了：这期间的声音没有录下，恢复时从那一刻重新开始
    if (lost || room == BUFFERS) captured = now;
    else if (now >= captured + PERIOD) { waiting[room++] = captured; captured += PERIOD; made++; }
    seed = seed * 1103515245 + 12345;
    // 送来的时间有早有晚，最多晚 6 毫秒；堵住以后一口气送来
    if (!blocked && room && now >= waiting[0] + PERIOD + (seed >> 16) % 288) {
      for (uint64_t i = 0; i < room; i++) put(r, now, waiting[i], PERIOD);
      room = 0;
    }
    if (now >= tick) {
      for (int k = 0; k < 2; k++) audio_feed_idle(&r->feed[k], r->ring[k], now, r->client);
      tick = now + timer.least + (seed >> 8) % (timer.most - timer.least + 1);
    }
    if (now % reader.size < STEP && now >= OFFSET + reader.size) {
      from = now / reader.size * reader.size - OFFSET - reader.size;
      reading = now + (reader.pointer == BEFORE ? (seed >> 20) % (reader.size / 2 < PERIOD ? reader.size / 2 : PERIOD) / STEP * STEP : 0);
      if (reader.pointer != NEVER && (reader.pointer != FROZEN || now < FREEZE)) {
        r->client = reader.pointer == START ? from : from + reader.size;
        if (reader.pointer == BEHIND) r->client -= r->client < 4096 ? r->client : 4096;
      }
    }
    if (reading && now >= reading) { take(r, from, reader.size, &h); reading = 0; }
  }
  assert(made);
  return h;
}

static void test_stalls(void)
{
  static struct recording r;
  static const struct { uint64_t length; bool lost; const char *what; } cases[] = {
    {0, true, "没有断流"}, {960, true, "缺 20 毫秒"}, {4800, true, "缺 100 毫秒"}, {AUDIO_RING_FRAMES, true, "缺一圈"}, {9600, true, "缺 200 毫秒"},
    {240000, true, "缺 5 秒"}, {2880000, true, "缺 1 分钟"},
    {480, false, "晚 10 毫秒"}, {960, false, "晚 20 毫秒"}, {2400, false, "晚 50 毫秒"}, {4800, false, "晚 100 毫秒"}, {9600, false, "晚 200 毫秒"}, {240000, false, "晚 5 秒"},
  };
  for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    memset(&r, 0, sizeof(r));
    const struct stall stall = {48000 + 100, cases[i].length, cases[i].lost};
    struct heard h = record(&r, 144000 + cases[i].length, &stall, 1, prompt, usual);
    printf("%s：旧声音 %llu 帧，静音 %llu，声音 %llu，接缝 %llu\n", cases[i].what, (unsigned long long)h.old, (unsigned long long)h.silent, (unsigned long long)h.sound,
           (unsigned long long)h.breaks);
    assert(h.old == 0 && h.early <= PERIOD);
    // 静音是开头还没有声音的一小段、断掉的部分，以及恢复时多丢的一段
    uint64_t least = cases[i].lost ? cases[i].length : cases[i].length > BUFFERS * PERIOD ? cases[i].length - BUFFERS * PERIOD : 0;
    if (cases[i].lost) assert(h.silent + PERIOD >= least && h.silent <= least + 4 * PERIOD);
    else assert(h.silent <= cases[i].length + 4 * PERIOD);
    // 恢复以后一直连续：开头一处，断的地方最多两处
    assert(h.breaks <= (cases[i].length ? 3 : 1));
    const struct audio_feed *f = &r.feed[0];
    assert(f->jumps <= 1 && f->surplus == 0 && f->placed + f->late <= f->next && !f->hushed && !f->exposed);
  }
  // 晚 10 毫秒在系统留的余量以内，听不出来
  memset(&r, 0, sizeof(r));
  const struct stall brief = {48000 + 100, 480, false};
  assert(record(&r, 144000, &brief, 1, prompt, usual).breaks == 1 && r.feed[0].jumps == 0 && r.feed[0].late == 0);
}

static const char *const pointers[] = {"读完再写", "先写再读", "写开头", "不写", "写了半秒", "落后 4096 帧"};

// 断流时定时器也来得晚：读不到一圈以前的声音。断流和定时器的先后每次都不同
static void test_slow_timer(void)
{
  enum { MS = 48 };
  static struct recording r;
  static const struct { struct timer timer; struct reader reader; } cases[] = {
    {{80 * MS, 80 * MS}, {READ, AFTER}}, {{100 * MS, 100 * MS}, {READ, AFTER}}, {{125 * MS, 125 * MS}, {READ, AFTER}}, {{TICK, 100 * MS}, {READ, AFTER}},
    {{100 * MS, 100 * MS}, {READ, BEFORE}}, {{100 * MS, 100 * MS}, {READ, START}}, {{100 * MS, 100 * MS}, {256, AFTER}}, {{100 * MS, 100 * MS}, {512, BEFORE}},
    {{80 * MS, 80 * MS}, {2048, BEFORE}}, {{68 * MS, 68 * MS}, {4096, AFTER}}, {{TICK, 68 * MS}, {READ, NEVER}},
    // 不知道系统读到哪里
    {{80 * MS, 80 * MS}, {READ, NEVER}}, {{100 * MS, 100 * MS}, {READ, NEVER}}, {{TICK, 100 * MS}, {READ, NEVER}}, {{100 * MS, 100 * MS}, {2048, NEVER}},
    {{80 * MS, 80 * MS}, {READ, FROZEN}}, {{100 * MS, 100 * MS}, {READ, FROZEN}}, {{TICK, 100 * MS}, {READ, FROZEN}},
    {{80 * MS, 80 * MS}, {READ, BEHIND}}, {{100 * MS, 100 * MS}, {READ, BEHIND}}, {{TICK, 100 * MS}, {READ, BEHIND}},
  };
  for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    uint64_t old = 0, hushed = 0;
    for (unsigned begin = 0; begin < 40; begin++) {
      for (int lost = 0; lost < 2; lost++) {
        memset(&r, 0, sizeof(r));
        const struct stall stall = {48000 + begin * 11 * STEP, 48000, lost != 0};
        struct heard h = record(&r, 144000, &stall, 1, cases[i].timer, cases[i].reader);
        old += h.old;
        hushed += r.feed[0].hushed;
        assert(h.breaks <= 3 && r.feed[0].jumps <= 1);
        // 没有真的来不及时不能这样报告
        assert(!r.feed[0].exposed && r.feed[0].slowest + STEP >= cases[i].timer.most / 2);
      }
    }
    printf("定时器隔 %u 到 %u 毫秒，每次读 %u 帧，%s：旧声音 %llu 帧，提前静音 %llu\n", cases[i].timer.least / MS, cases[i].timer.most / MS, cases[i].reader.size,
           pointers[cases[i].reader.pointer], (unsigned long long)old, (unsigned long long)hushed);
    assert(old == 0);
  }
  // 平时准时，断流以后才第一次晚 80 毫秒，也不知道系统读到哪里
  for (unsigned begin = 0; begin < 40; begin++) {
    static int16_t one[PERIOD * AUDIO_CHANNELS];
    struct audio_feed *f = &r.feed[0];
    for (unsigned i = 0; i < PERIOD * 2; i++) one[i] = 1;
    audio_feed_start(f, r.ring[0]);
    const uint64_t last = 48000 + begin * STEP;
    for (uint64_t now = PERIOD; now <= last; now += STEP) {
      if (now % PERIOD == 0) audio_feed_write(f, r.ring[0], now, 0, one, PERIOD);
      if (now % PERIOD == 0) assert(audio_feed_idle(f, r.ring[0], now, 0) == (now > 2 * AUDIO_RING_FRAMES ? 5 : 10));     // 不可信时来得勤一些
    }
    const uint64_t stop = last / PERIOD * PERIOD;
    for (uint64_t at = stop; at < stop + 80 * MS - OFFSET; at++) assert(!r.ring[0][at % AUDIO_RING_FRAMES]);
    // 晚得来不及：整圈都是静音，之后的声音照常放
    audio_feed_idle(f, r.ring[0], stop + 200 * MS, 0);
    assert(f->exposed && !audio_peak(r.ring[0], AUDIO_RING_FRAMES));
    audio_feed_write(f, r.ring[0], stop + 210 * MS, 0, one, PERIOD);
    audio_feed_write(f, r.ring[0], stop + 220 * MS, 0, one, PERIOD);
    assert(f->jumps == 1 && f->next == stop + 220 * MS && r.ring[0][(f->next - 1) % AUDIO_RING_FRAMES] == 1);
  }
  // 晚到四分之一秒，怎样都来不及：说得出来
  memset(&r, 0, sizeof(r));
  const struct stall stall = {48000, 96000, true};
  record(&r, 192000, &stall, 1, (struct timer){250 * MS, 250 * MS}, usual);
  assert(r.feed[0].exposed && r.feed[0].slowest >= 250 * MS);
}

// 没有断流时，定时器来得再晚、系统一次读多少，声音都是连续的，早晚也不变
static void test_no_harm(void)
{
  static struct recording r;
  static const unsigned sizes[] = {128, 256, 512, 1024, 2048, 4096};
  for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
    for (enum pointer pointer = AFTER; pointer <= BEHIND; pointer++) {
      for (unsigned most = TICK; most <= 9600; most *= 2) {
        memset(&r, 0, sizeof(r));
        struct heard h = record(&r, 480000, 0, 0, (struct timer){TICK, most}, (struct reader){sizes[i], pointer});
        const struct audio_feed *f = &r.feed[0];
        // 既不知道系统读到哪里，定时器又晚得厉害时，只留出每次读 2048 帧的余地
        if (pointer >= NEVER && sizes[i] > 2048 && most > 72 * 48) continue;
        assert(h.old == 0 && h.early == 0 && h.breaks == 1 && h.silent < 2 * PERIOD + 300 && !f->exposed && !f->late && !f->surplus && !f->jumps);
        assert(!f->hushed || (pointer >= NEVER && most > 72 * 48));
      }
    }
  }
}

// 系统写的位置在共享内存里，写什么都不能让我们清掉还没有读的声音，也不能越界
static void test_pointer(void)
{
  static struct recording r;
  static const int16_t one[PERIOD * AUDIO_CHANNELS] = {1};
  struct audio_feed *f = &r.feed[0];
// 有声音送来，不是断流，定时器一直准时
#define look(now, client) (f->ticked = (now), f->recent[0] = 0, audio_feed_write(f, r.ring[0], now, client, one, PERIOD))
  audio_feed_start(f, r.ring[0]);
  // 上一次录音留下的数不算，之后的第一个数还不能说明什么，第二个数说明第一个数之前都读完了
  audio_feed_idle(f, r.ring[0], 10, 5000);
  look(6000, 5000);
  assert(!f->read && f->cleared == 8192);
  look(6100, 2048);
  assert(!f->read);
  look(6200, 3072);
  assert(f->read == 2048 && f->cleared == 2048 + 8192);
  look(9000, 3072);
  assert(f->read == 2048);                                // 最后一块可能还在读，过多久都不算
  look(10000, 5120);
  assert(f->read == 4096 && f->cleared == 4096 + 8192);   // 隔了很久才看到的不止一块，按平时的一块算
  // 往回走，跑到时钟前面：不可信
  look(10100, 1024);
  assert(!f->read);
  look(10200, 6000);
  look(10300, 10301);
  look(10800, 10302);
  assert(!f->read);
  // 没有超过时钟，但是比系统最多能读到的还靠前：只算到那里
  audio_feed_start(f, r.ring[0]);
  audio_feed_idle(f, r.ring[0], 1, 0);
  look(20000, 19000);
  look(20001, 19999);
  assert(f->read == 19000 && f->cleared <= 20001 - OFFSET + 8192);
  // 乱写
  uint32_t seed = 9;
  uint64_t now = 0;
  audio_feed_start(f, r.ring[0]);
  for (int i = 0; i < 200000; i++) {
    seed = seed * 1103515245 + 12345;
    now += (seed >> 16) % 700;
    uint64_t client = seed >> 30 == 0 ? ~0ull - seed : seed >> 30 == 1 ? now - (seed >> 8) % 3000 : seed >> 30 == 2 ? now + seed % 100 : 0;
    if (seed >> 13 & 1) audio_feed_idle(f, r.ring[0], now, client);
    else audio_feed_write(f, r.ring[0], now, client, one, PERIOD);
    assert(f->cleared >= now + AUDIO_AHEAD && f->cleared <= AUDIO_RING_FRAMES + (now > OFFSET ? now - OFFSET : 0));
  }
}

// 录 30 分钟，每隔几秒断一次，长短不一，两种情况都有
static void test_long(void)
{
  static struct recording r;
  static struct stall stalls[600];
  uint64_t at = 20000, missing = 0;
  unsigned count = 0;
  uint32_t seed = 3;
  while (at < 30ull * 60 * 48000 - 48000 && count < 600) {
    seed = seed * 1103515245 + 12345;
    stalls[count] = (struct stall){at, (seed >> 16) % 20000 + 48, seed >> 31 != 0};
    missing += stalls[count].length;
    at += stalls[count++].length + 140000;
  }
  memset(&r, 0, sizeof(r));
  struct heard h = record(&r, 30ull * 60 * 48000, stalls, count, prompt, usual);
  printf("30 分钟断 %u 次：旧声音 %llu 帧，放早了的 %llu，静音 %llu，断流 %llu，重新对准 %u 次\n", count, (unsigned long long)h.old, (unsigned long long)h.early,
         (unsigned long long)h.silent, (unsigned long long)missing, r.feed[0].jumps);
  // 断流后的第一段按“送晚了”放在原来的位置，其实是新录的，所以每次最多有一段放早了
  assert(count > 500 && h.old == 0 && h.early <= (uint64_t)r.feed[0].jumps * PERIOD && h.silent <= missing + count * 4 * PERIOD && h.breaks <= 3 * count);
  // 每一帧都有去处：放进环里的、丢掉的、断流留空的，加起来就是时间轴走过的长度
  const struct audio_feed *f = &r.feed[0];
  assert(f->placed + f->late + f->silent + PERIOD + AUDIO_FEED_SLACK >= f->next && f->placed + f->late + f->silent <= f->next);
}

// 反复启停：重新开始以后听不到上一次录的
static void test_restarts(void)
{
  static struct recording r;
  memset(&r, 0, sizeof(r));
  for (unsigned round = 1; round < 200; round++) {
    // 上一次留在环里的内容都标成很久以后录的，读到就算旧声音
    for (uint32_t i = 0; i < AUDIO_RING_FRAMES; i++) r.ring[1][i] = 20000;
    struct heard h = record(&r, round * 911, 0, 0, prompt, usual);
    assert(h.old == 0);
  }
}

static void test_feed(void)
{
  static struct recording r;
  struct audio_feed *f = &r.feed[0];
  int16_t *ring = r.ring[0];
  int16_t one[PERIOD * AUDIO_CHANNELS], two[PERIOD * AUDIO_CHANNELS];
  for (int i = 0; i < PERIOD * 2; i++) { one[i] = 1; two[i] = 2; }
  audio_feed_start(f, ring);
  audio_feed_write(f, ring, 5000, 0, one, PERIOD);
  assert(f->next == 5000 && ring[4520] == 1 && ring[4519] == 0 && ring[4999] == 1 && ring[5000] == 0);
  // 比时钟走得快，多出来的丢掉，不往回写
  audio_feed_write(f, ring, 5000, 0, two, PERIOD);
  audio_feed_write(f, ring, 5000, 0, two, PERIOD);
  assert(f->next == 5480 && f->surplus == PERIOD && f->jumps == 0 && ring[4999] == 1 && ring[5000] == 2 && ring[5480] == 0);
  // 晚了 30 秒的旧包：它的位置早已不在环里，整段丢掉，环里全是静音
  audio_feed_idle(f, ring, 5000 + 30 * 48000, 0);
  assert(audio_peak(ring, AUDIO_RING_FRAMES) == 0);
  audio_feed_write(f, ring, 5000 + 30 * 48000, 0, two, PERIOD);
  assert(audio_peak(ring, AUDIO_RING_FRAMES) == 0 && f->late == PERIOD && f->jumps == 0);
  // 之后按正常间隔到来的，从现在重新对准
  uint64_t now = 5480 + 30 * 48000;
  audio_feed_write(f, ring, now, 0, one, PERIOD);
  assert(f->jumps == 1 && f->next == now && ring[(now - 1) % AUDIO_RING_FRAMES] == 1 && ring[(now - 481) % AUDIO_RING_FRAMES] == 0);
  // 一部分已经不在环里的旧包，只放还在的部分
  audio_feed_start(f, ring);
  audio_feed_write(f, ring, PERIOD, 0, one, PERIOD);
  uint64_t edge = PERIOD + 100 + AUDIO_RING_FRAMES - AUDIO_AHEAD;
  audio_feed_write(f, ring, edge, 0, two, PERIOD);
  assert(f->late == 100 && ring[PERIOD + 99] == 0 && ring[PERIOD + 100] == 2 && ring[2 * PERIOD - 1] == 2 && ring[2 * PERIOD] == 0);
  // 没有内容的一段不改变任何东西
  struct audio_feed same = *f;
  audio_feed_write(f, ring, edge, 0, one, 0);
  assert(!memcmp(&same, f, sizeof(same)));
}

static void test_flow(void)
{
  // 每秒来多少帧，几秒以后算断流，0 表示一直不算
  static const struct { uint32_t frames; int seconds; } cases[] = {
    {48000, 0}, {47000, 0}, {36000, 0}, {35000, 48}, {24000, 4}, {4800, 2}, {100, 2}, {1, 2}, {0, 1}};
  for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    struct audio_flow flow = {0};
    uint32_t total = 0;
    int second = 1;
    while (second < 1000 && audio_flows(&flow, total += cases[i].frames)) second++;
    assert(second == (cases[i].seconds ? cases[i].seconds : 1000));
  }
  // 一秒里只来了十分之一，后来正常：不算。总数绕回来也没有关系
  struct audio_flow flow = {.before = 0xFFFFFF00};
  uint32_t total = flow.before;
  for (int second = 0; second < 1000; second++) assert(audio_flows(&flow, total += second % 5 ? 48000 : 4800));
}

// 能继续录，但是录得不好：说得出每秒实际来了多少、补了多少静音，停下时有总数
static void test_quality(void)
{
  static const struct { uint32_t frames, every, rate, silence; } cases[] = {
    {480, 480, 48000, 0}, {360, 480, 36000, 250}, {476, 480, 47600, 8}, {456, 480, 45600, 50}, {1, 480, 100, 998}, {240, 480, 24000, 500}};
  static struct recording r;
  static int16_t one[PERIOD * AUDIO_CHANNELS];
  struct audio_feed *f = &r.feed[0];
  for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    struct audio_quality q = {0};
    audio_feed_start(f, r.ring[0]);
    unsigned news = 0;
    uint64_t now = 0;
    for (; now < 60 * 48000; now += PERIOD) {
      if (now >= 4800) audio_feed_write(f, r.ring[0], now, 0, one, cases[i].frames);
      audio_feed_idle(f, r.ring[0], now, 0);
      news += audio_quality_check(&q, f, now);
    }
    const struct audio_share recent = audio_quality_recent(&q), total = audio_quality_total(&q, f, now - PERIOD);
    printf("每 10 毫秒来 %u 帧：最近 10 秒每秒 %u 帧，千分之 %u 是静音；一共每秒 %u 帧，千分之 %u\n", cases[i].frames, recent.rate, recent.silence, total.rate, total.silence);
    assert(abs((int)recent.rate - (int)cases[i].rate) <= 60 && abs((int)recent.silence - (int)cases[i].silence) <= 4);
    assert(abs((int)total.rate - (int)cases[i].rate) <= 60 && abs((int)total.silence - (int)cases[i].silence) <= 4);
    assert(q.poor == (cases[i].silence > 20) && news == q.poor && q.worst + 4 >= cases[i].silence);
  }
  // 中间断了 1 秒：变坏一次，10 秒以后恢复。总数里还看得出来
  struct audio_quality q = {0};
  audio_feed_start(f, r.ring[0]);
  assert(!audio_quality_check(&q, f, 1000) && audio_quality_total(&q, f, 1000).silence == 1000);      // 一直没有声音
  uint64_t now = 0, bad = 0, good = 0;
  for (; now < 60 * 48000; now += PERIOD) {
    if (now < 20 * 48000 || now >= 21 * 48000) audio_feed_write(f, r.ring[0], now, 0, one, PERIOD);
    audio_feed_idle(f, r.ring[0], now, 0);
    if (audio_quality_check(&q, f, now)) *(q.poor ? &bad : &good) = now / 48000;
  }
  const uint32_t silence = audio_quality_total(&q, f, now).silence;
  assert(q.changes == 2 && bad >= 20 && bad <= 22 && good >= 30 && good <= 33 && q.worst >= 95 && q.worst <= 110 && silence >= 15 && silence <= 20);
}

static void test_level(void)
{
  // 左边：直流 300 加上振幅 40 的正弦；右边：没有声音
  static int16_t part[480 * AUDIO_CHANNELS];
  struct audio_level level = {0};
  assert(audio_level_mean(&level, 0) == 0 && audio_level_rms10(&level, 0) == 0);
  for (int k = 0; k < 6000; k++) {                          // 一分钟，不溢出
    for (int i = 0; i < 480; i++) {
      part[2 * i] = (int16_t)(300 + lround(40 * sin(2 * M_PI * i / 48)));
      part[2 * i + 1] = 0;
    }
    audio_level_add(&level, part, 480);
  }
  assert(level.frames == 60 * 48000 && level.peak[0] == 340 && level.peak[1] == 0);
  assert(audio_level_mean(&level, 0) == 300 && audio_level_mean(&level, 1) == 0);
  assert(abs((int)audio_level_rms10(&level, 0) - 283) <= 2 && audio_level_rms10(&level, 1) == 0);
  // 最大的声音，以及负的直流
  level = (struct audio_level){0};
  for (int i = 0; i < 480; i++) { part[2 * i] = i & 1 ? 32767 : -32768; part[2 * i + 1] = -7; }
  for (int k = 0; k < 6000; k++) audio_level_add(&level, part, 480);
  assert(abs((int)audio_level_rms10(&level, 0) - 327675) <= 2 && level.peak[0] == 32768);
  assert(audio_level_mean(&level, 1) == -7 && audio_level_rms10(&level, 1) == 0 && level.peak[1] == 7);
}

// 半秒的声音，两路各是一个方波，振幅为 0 就是没有声音。返回有没有换过
static bool half_second(struct audio_pick *pick, int16_t main_size, int16_t sub_size)
{
  int16_t part[480 * AUDIO_CHANNELS];
  bool changed = false;
  for (int i = 0; i < 480; i++) { part[2 * i] = i & 1 ? main_size : (int16_t)-main_size; part[2 * i + 1] = i & 1 ? sub_size : (int16_t)-sub_size; }
  for (int k = 0; k < 50; k++) changed |= audio_pick_update(pick, part, 480);
  return changed;
}

static void test_pick(void)
{
  struct audio_pick pick = {0};
  assert(!half_second(&pick, 9, 9) && pick.channel == 0);   // 都有声音，用主麦克风
  assert(!half_second(&pick, 0, 0) && pick.channel == 0);   // 都没有，不换
  assert(!half_second(&pick, 9, 0) && pick.channel == 0);
  assert(half_second(&pick, 0, 9) && pick.channel == 1);    // v133：只有副麦克风有声音
  assert(!half_second(&pick, 0, 9) && pick.channel == 1);
  assert(!half_second(&pick, 9, 9) && pick.channel == 1);   // 换过以后不来回换
  assert(half_second(&pick, 9, 0) && pick.channel == 0);
  // v134：没有工作的那一路开头有启动时的响声，要到下一个半秒才换
  pick = (struct audio_pick){0};
  assert(!half_second(&pick, 4, 15) && pick.channel == 0);
  assert(half_second(&pick, 0, 15) && pick.channel == 1);
  // v167，增益 1 dB：两只都在工作，底噪只有 0.9，不能当成没有声音
  pick = (struct audio_pick){0};
  int16_t quiet[480 * AUDIO_CHANNELS];
  for (int i = 0; i < 480; i++) { quiet[2 * i] = (int16_t)(i % 5 == 4 ? 0 : i & 1 ? 1 : -1); quiet[2 * i + 1] = i & 1 ? 1 : -1; }
  for (int k = 0; k < 50; k++) assert(!audio_pick_update(&pick, quiet, 480));
  assert(pick.channel == 0);
  for (int i = 0; i < 480; i++) quiet[2 * i] = 0;
  for (int k = 0; k < 50; k++) audio_pick_update(&pick, quiet, 480);
  assert(pick.channel == 1);
  // 换过以后交给系统的是另一路
  static int16_t ring[AUDIO_RING_FRAMES];
  const int16_t samples[6] = {1, -1, 2, -2, 3, -3};
  audio_ring_write(ring, 0, samples + 1, 3);
  assert(ring[0] == -1 && ring[1] == -2 && ring[2] == -3 && ring[3] == 0);
}

int main(void)
{
  setvbuf(stdout, 0, _IOLBF, 0);                          // 断言失败时也能看到前面的数字
  test_pick();
  test_flow();
  test_level();
  test_feed();
  test_quality();
  test_stalls();
  test_slow_timer();
  test_no_harm();
  test_pointer();
  test_long();
  test_restarts();
  test_clock(19200000);
  test_clock(24000000);
  test_clock(62500000);
  test_tone();
  test_write();
  puts("AudioRing 通过");
}
