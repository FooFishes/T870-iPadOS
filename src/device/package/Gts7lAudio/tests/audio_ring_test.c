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

static void test_feed(void)
{
  struct audio_feed feed = {0};
  assert(audio_feed_place(&feed, 5000, 480) == 4520);
  // 到达时间有早有晚，位置仍然连续
  for (uint64_t i = 1; i < 1000; i++) assert(audio_feed_place(&feed, 5000 + i * 480 + i * 37 % 600, 480) == 4520 + i * 480);
  assert(feed.jumps == 0);
  uint64_t now = 5000 + 1000 * 480 + 5000;                 // 停顿了 100 毫秒
  assert(audio_feed_place(&feed, now, 480) == now - 480 && feed.jumps == 1);
  assert(audio_feed_place(&feed, now + 480, 480) == now && feed.jumps == 1);
  feed = (struct audio_feed){0};
  assert(audio_feed_place(&feed, 100, 480) == 0);
  assert(audio_feed_place(&feed, 580, 480) == 480 && feed.jumps == 0);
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
  // 换过以后交给系统的是另一路
  static int16_t ring[AUDIO_RING_FRAMES];
  const int16_t samples[6] = {1, -1, 2, -2, 3, -3};
  audio_ring_write(ring, 0, samples + 1, 3);
  assert(ring[0] == -1 && ring[1] == -2 && ring[2] == -3 && ring[3] == 0);
}

int main(void)
{
  test_pick();
  test_level();
  test_feed();
  test_clock(19200000);
  test_clock(24000000);
  test_clock(62500000);
  test_tone();
  test_write();
  puts("AudioRing 通过");
}
