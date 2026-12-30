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
// 模拟录音的三方：ADSP 每 480 帧送来一段，驱动写进环里，系统按时钟每次读走 1024 帧。每个采样里写着它是第几帧录下的，
// 分在两个环里（低 15 位、其余各位加 1），所以读出来能知道是不是旧声音。环里是 0 就是静音
enum { PERIOD = 480, READ = 1024, OFFSET = 1440, TICK = 480, BUFFERS = 8, STEP = 48 };   // OFFSET 和 TICK 同 Gts7lAudio.cpp
struct stall { uint64_t from, length; bool lost; };       // lost：ADSP 停了，没有录下；否则只是驱动没有及时来取
struct heard { uint64_t old, early, silent, sound, breaks; };
struct recording {
  struct audio_feed feed[2];
  int16_t ring[2][AUDIO_RING_FRAMES];
  uint64_t before;                                       // 上一个有声音的帧里写着的编号
};

static void put(struct recording *r, uint64_t now, uint64_t captured, uint32_t count)
{
  static int16_t part[2][PERIOD * AUDIO_CHANNELS];
  for (uint32_t i = 0; i < count; i++) {
    part[0][2 * i] = (int16_t)((captured + i) & 0x7fff);
    part[1][2 * i] = (int16_t)(((captured + i) >> 15) + 1);
  }
  for (int k = 0; k < 2; k++) audio_feed_write(&r->feed[k], r->ring[k], now, part[k], count);
}

// 读出 [from, from + READ)。录下的时间与读到的位置相差超过一段加上容许的误差，就是旧声音，或者放早了的新声音
static void take(struct recording *r, uint64_t from, struct heard *h)
{
  for (uint64_t f = from; f < from + READ; f++) {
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

// 从 begin 时刻开始录 length 帧，途中断流几次。定时器每 tick 帧来一次
static struct heard record(struct recording *r, uint64_t length, const struct stall *stalls, unsigned count, unsigned tick)
{
  struct heard h = {0};
  uint64_t captured = 0, made = 0, waiting[BUFFERS], room = 0;     // 正在录的一段从哪里开始；做好了还没有取走的
  uint32_t seed = 7;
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
    if (now % tick == 0) for (int k = 0; k < 2; k++) audio_feed_idle(&r->feed[k], r->ring[k], now);
    if (now % READ < STEP && now >= OFFSET + READ) take(r, now / READ * READ - OFFSET - READ, &h);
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
    struct heard h = record(&r, 144000 + cases[i].length, &stall, 1, TICK);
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
    assert(f->jumps <= 1 && f->surplus == 0 && f->placed + f->late <= f->next);
  }
  // 定时器每次都晚 40 毫秒也来得及
  memset(&r, 0, sizeof(r));
  const struct stall gone = {48000 + 100, 240000, true};
  assert(record(&r, 384000, &gone, 1, TICK + 1920).old == 0);
  // 晚 10 毫秒在系统留的余量以内，听不出来
  memset(&r, 0, sizeof(r));
  const struct stall brief = {48000 + 100, 480, false};
  assert(record(&r, 144000, &brief, 1, TICK).breaks == 1 && r.feed[0].jumps == 0 && r.feed[0].late == 0);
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
  struct heard h = record(&r, 30ull * 60 * 48000, stalls, count, TICK);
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
    struct heard h = record(&r, round * 911, 0, 0, TICK);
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
  audio_feed_write(f, ring, 5000, one, PERIOD);
  assert(f->next == 5000 && ring[4520] == 1 && ring[4519] == 0 && ring[4999] == 1 && ring[5000] == 0);
  // 比时钟走得快，多出来的丢掉，不往回写
  audio_feed_write(f, ring, 5000, two, PERIOD);
  audio_feed_write(f, ring, 5000, two, PERIOD);
  assert(f->next == 5480 && f->surplus == PERIOD && f->jumps == 0 && ring[4999] == 1 && ring[5000] == 2 && ring[5480] == 0);
  // 晚了 30 秒的旧包：它的位置早已不在环里，整段丢掉，环里全是静音
  audio_feed_idle(f, ring, 5000 + 30 * 48000);
  assert(audio_peak(ring, AUDIO_RING_FRAMES) == 0);
  audio_feed_write(f, ring, 5000 + 30 * 48000, two, PERIOD);
  assert(audio_peak(ring, AUDIO_RING_FRAMES) == 0 && f->late == PERIOD && f->jumps == 0);
  // 之后按正常间隔到来的，从现在重新对准
  uint64_t now = 5480 + 30 * 48000;
  audio_feed_write(f, ring, now, one, PERIOD);
  assert(f->jumps == 1 && f->next == now && ring[(now - 1) % AUDIO_RING_FRAMES] == 1 && ring[(now - 481) % AUDIO_RING_FRAMES] == 0);
  // 一部分已经不在环里的旧包，只放还在的部分
  audio_feed_start(f, ring);
  audio_feed_write(f, ring, PERIOD, one, PERIOD);
  uint64_t edge = PERIOD + 100 + AUDIO_RING_FRAMES - AUDIO_AHEAD;
  audio_feed_write(f, ring, edge, two, PERIOD);
  assert(f->late == 100 && ring[PERIOD + 99] == 0 && ring[PERIOD + 100] == 2 && ring[2 * PERIOD - 1] == 2 && ring[2 * PERIOD] == 0);
  // 没有内容的一段不改变任何东西
  struct audio_feed same = *f;
  audio_feed_write(f, ring, edge, one, 0);
  assert(!memcmp(&same, f, sizeof(same)));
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
  test_level();
  test_feed();
  test_stalls();
  test_long();
  test_restarts();
  test_clock(19200000);
  test_clock(24000000);
  test_clock(62500000);
  test_tone();
  test_write();
  puts("AudioRing 通过");
}
