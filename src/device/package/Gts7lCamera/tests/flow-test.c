// gcc -std=gnu11 -Wall -Wextra -Werror -fsanitize=address,undefined tests/flow-test.c plugin/Flow.c -o /tmp/t && /tmp/t
#include <stdio.h>
#include <stdlib.h>
#include "../plugin/Flow.h"

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAILED line %d: %s ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } while (0)
static const uint64_t ms = 1000000, second = 1000000000;

static void photos(void) {
  struct photos p = {0};
  CHECK(!photo_wanted(&p, 0) && !photos_close(&p), "no capture");
  photos_open(&p);
  CHECK(photo_tried(&p, 0, true) == PHOTO_AGAIN, "nothing wanted");
  // 一次快门，第一次交付失败，第二次成功：只有一张
  CHECK(photo_wanted(&p, 0), " ");
  CHECK(photo_tried(&p, 33 * ms, false) == PHOTO_AGAIN && p.waiting == 1, " ");
  CHECK(photo_tried(&p, 66 * ms, true) == PHOTO_DONE && !p.waiting, " ");
  // 任意顺序：结果的数量总是等于请求的数量，等得最久的不超过期限太多
  srand(1);
  for (int run = 0; run < 2000; run++) {
    uint32_t wanted = 0, refused = 0, done = 0, failed = 0, waiting = 0;
    uint64_t now = 0, quiet = 0;                 // quiet：有请求在等，而没有任何结果的时间
    photos_open(&p);
    const int bad = rand() % 101;                // 交付失败的机会，百分之几
    for (int i = 0; i < 300; i++) {
      now += 33 * ms;
      if (!(rand() % 10)) { if (photo_wanted(&p, now)) wanted++; else refused++; if (!waiting++) quiet = now; }
      if (!waiting) continue;
      const enum photo_step step = photo_tried(&p, now, rand() % 100 >= bad);
      done += step == PHOTO_DONE;
      failed += step == PHOTO_FAILED;
      if (step != PHOTO_AGAIN) { waiting--; quiet = now; }
      CHECK(now - quiet <= (PHOTO_PATIENCE_MS + 33) * ms, "waited %llu ms", (unsigned long long)((now - quiet) / ms));
    }
    failed += photos_close(&p);
    CHECK(wanted == done + failed && !refused && !photo_wanted(&p, now), "%u wanted, %u done, %u failed", wanted, done, failed);
  }
}

static void feeding(void) {
  uint64_t last = 0, now = 0;
  bool over = false;
  // 失败和成功交替 1201 次，不算断流；失败立刻返回，或者每次等满一秒，结论都一样
  for (int i = 0; i < 1201 && !over; i++) { now += i & 1 ? 33 * ms : second; over = feed_over(&last, now, i & 1 ? FEED_FRAME : FEED_NOTHING); }
  CHECK(!over, "alternating");
  for (int slow = 0; slow < 2; slow++) {
    uint64_t start = now = last = 5 * second;
    for (over = false; !over; ) { now += slow ? second : ms; over = feed_over(&last, now, FEED_NOTHING); }
    CHECK(now - start > 3 * second && now - start <= 4 * second, "%llu ms", (unsigned long long)((now - start) / ms));
  }
  CHECK(feed_over(&last, last + 1, FEED_BROKEN), "broken");
}

static uint64_t jitter(uint64_t at) { return at + (uint64_t)(rand() % 3000) * 1000; }     // 最多 3 毫秒

static void pacing(void) {
  const uint32_t rates[] = {15, 20, 24, 25, 30, 60, 0};
  for (unsigned i = 0; i < sizeof(rates) / sizeof(*rates); i++) {
    struct pace p = {0};
    struct meter m = {0};
    uint32_t taken = 0, widest = 0;
    uint64_t before = 0;
    for (uint32_t frame = 1; frame <= 300; frame++) {
      const uint64_t at = jitter(second + frame * second / 30);
      if (!pace_take(&p, at, rates[i])) continue;
      meter_add(&m, at, frame);                  // 编号连续增加，所以量到的是传感器的帧率，不是挑过之后的
      if (before && at - before > widest * ms) widest = (uint32_t)((at - before) / ms);
      before = at;
      taken++;
    }
    const uint32_t wanted = rates[i] && rates[i] < 30 ? rates[i] * 10 : 300;
    CHECK(taken + 1 >= wanted && taken <= wanted + 1 && widest <= 70, "rate %u: %u frames, %u ms", rates[i], taken, widest);
    CHECK(m.period > 31 * ms && m.period < 36 * ms, "rate %u: period %llu us", rates[i], (unsigned long long)m.period / 1000);
  }
  // 中途停了 5 秒：之后不会补发
  struct pace p = {0};
  pace_take(&p, second, 15);
  CHECK(pace_take(&p, 6 * second, 15) && !pace_take(&p, 6 * second + 33 * ms, 15) && pace_take(&p, 6 * second + 67 * ms, 15), "after a pause");
}

// 报告里的表：均匀的 15、20、25、30 帧都不算缺；30 帧里少一帧算一帧
static void rhythm(void) {
  const uint32_t rates[] = {15, 20, 24, 25, 30};
  for (unsigned i = 0; i < sizeof(rates) / sizeof(*rates); i++)
    for (uint32_t lost = 0; lost < 4; lost++)
      for (int shaken = 0; shaken < 2; shaken++) {
        struct rhythm r = {0};
        for (uint32_t frame = 0; frame < rates[i] * 10; frame++) {
          if (frame >= 100 && frame < 100 + lost) continue;
          const uint64_t at = 77 * second + frame * second / rates[i];
          rhythm_add(&r, (int64_t)(shaken ? jitter(at) : at));
        }
        CHECK(r.missing == lost, "rate %u: %u missing instead of %u", rates[i], r.missing, lost);
      }
  // 暗处从 30 帧降到 15 帧，再回来
  struct rhythm r = {0};
  int64_t at = 0;
  for (int i = 0; i < 300; i++) rhythm_add(&r, at += (i / 100 == 1 ? 2 : 1) * (int64_t)second / 30);
  CHECK(!r.missing, "%u after a slower part", r.missing);
}

int main(void) {
  photos();
  feeding();
  pacing();
  rhythm();
  puts(failures ? "FAILED" : "all checks passed");
  return failures != 0;
}
