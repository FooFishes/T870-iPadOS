// gcc -std=gnu11 -Wall -Wextra -Werror -fsanitize=address,undefined tests/flow-test.c plugin/Flow.c -o /tmp/t && /tmp/t
#include <stdio.h>
#include <stdlib.h>
#include "../plugin/Flow.h"

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAILED line %d: %s ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } while (0)
static const uint64_t ms = 1000000, second = 1000000000;

// 每次按下都有一条记录，得到结果时填上。结果不能有第二个，也不能晚于期限太多
enum { most = 4000 };
static struct { uint64_t pressed; int result; } press[most];
static uint32_t pressed;                         // 最近一次的编号
static void settle(uint32_t number, uint64_t now, bool delivered) {
  CHECK(number && number <= pressed && !press[number].result, "photo %u has two results", number);
  CHECK(now - press[number].pressed <= (PHOTO_PATIENCE_MS + 66) * ms, "photo %u waited %llu ms", number, (unsigned long long)((now - press[number].pressed) / ms));
  press[number].result = delivered ? 1 : 2;
}
static bool want(struct photos *p, uint64_t now) {
  uint32_t number;
  const bool accepted = photo_wanted(p, now, &number);
  CHECK(number == pressed + 1, "number %u after %u", number, pressed);
  press[pressed = number].pressed = now;
  press[number].result = 0;
  if (!accepted) settle(number, now, false);     // 调用者马上报告失败
  return accepted;
}
static void expire(struct photos *p, uint64_t now) { for (uint32_t number; photo_expired(p, &number, now);) settle(number, now, false); }
static enum photo_step finish(struct photos *p, const struct photo *taken, uint64_t now, bool delivered) {
  const enum photo_step step = photo_tried(p, taken, now, delivered);
  CHECK(!delivered || step == PHOTO_DONE, "a delivered photo is done");
  if (step != PHOTO_AGAIN) settle(taken->number, now, step == PHOTO_DONE);
  return step;
}
// 过期的逐个算失败，直到取出一个可以交付的。交付的都没有过期
static bool take(struct photos *p, struct photo *taken, uint64_t now) {
  for (;;) {
    const enum photo_next next = photo_take(p, taken, now);
    if (next != PHOTO_LATE) { CHECK(next == PHOTO_NONE || now < taken->deadline, "an old photo"); return next == PHOTO_TAKEN; }
    CHECK(now >= taken->deadline, "not late");
    settle(taken->number, taken->deadline, false);
  }
}
static void all_settled(void) { for (uint32_t i = 1; i <= pressed; i++) CHECK(press[i].result, "photo %u has no result", i); }

static void photos(void) {
  struct photos p = {0};
  struct photo taken, second_one;
  CHECK(!want(&p, 0) && !take(&p, &taken, 0), "no capture");
  photos_open(&p);
  CHECK(!take(&p, &taken, 0), "nothing wanted");
  // 一次快门，第一次交付失败，第二次成功：只有一张
  CHECK(want(&p, 0) && take(&p, &taken, 0) && finish(&p, &taken, 33 * ms, false) == PHOTO_AGAIN, " ");
  CHECK(take(&p, &taken, 66 * ms) && finish(&p, &taken, 66 * ms, true) == PHOTO_DONE && !take(&p, &taken, 66 * ms), " ");
  // 报告里的情况：离期限 1 纳秒时查过一次，转换画面又用了 300 毫秒。取的时候已经过期，不能交付。后按的那个还可以
  const uint64_t limit = PHOTO_PATIENCE_MS * ms;
  CHECK(want(&p, 0) && want(&p, 0) && want(&p, second), " ");
  expire(&p, limit - 1);
  CHECK(p.waiting == 3 && take(&p, &taken, limit - 1) && finish(&p, &taken, limit - 1, true) == PHOTO_DONE, "just in time");
  CHECK(photo_take(&p, &taken, limit + 300 * ms) == PHOTO_LATE && !p.busy && p.waiting == 1, "late");
  settle(taken.number, limit, false);
  CHECK(photo_take(&p, &taken, limit + 300 * ms) == PHOTO_TAKEN && finish(&p, &taken, limit + 300 * ms, true) == PHOTO_DONE && !p.waiting, "the next one");
  CHECK(want(&p, 0) && photo_take(&p, &taken, limit) == PHOTO_LATE && photo_take(&p, &second_one, limit) == PHOTO_NONE, "exactly at the limit");
  settle(taken.number, limit, false);
  // 报告里的情况：同时按下三次，输出一直没有准备好。三个都在 2 秒时失败，不是 2、4、6 秒
  uint64_t now = second;
  for (int i = 0; i < 3; i++) want(&p, now);
  for (; now < 4 * second; now += 33 * ms) { expire(&p, now); if (take(&p, &taken, now)) finish(&p, &taken, now, false); }
  all_settled();
  // 排满之后马上得到失败，前面的不受影响。取走的一个也占着位置，因为它可能要放回来
  for (int i = 0; i < PHOTO_QUEUE; i++) CHECK(want(&p, now), "place %d", i);
  CHECK(take(&p, &taken, now) && !take(&p, &second_one, now) && !want(&p, now) && finish(&p, &taken, now, false) == PHOTO_AGAIN && !want(&p, now), "full");
  for (int i = 0; i < PHOTO_QUEUE; i++) CHECK(take(&p, &second_one, now) && second_one.number == taken.number + (uint32_t)i && finish(&p, &second_one, now, true) == PHOTO_DONE, "order");
  // 交付时采集停止、又重新开始，新的一次里也按了快门：取走的不能动新的，也不能放回去
  for (int delivered = 0; delivered < 2; delivered++) {
    CHECK(want(&p, now) && want(&p, now) && take(&p, &taken, now), " ");
    photos_close(&p);
    CHECK(!want(&p, now), "closed");
    expire(&p, now);
    photos_open(&p);
    CHECK(want(&p, now) && take(&p, &second_one, now), "the new capture has its own");
    CHECK(finish(&p, &taken, now, delivered) == (delivered ? PHOTO_DONE : PHOTO_FAILED) && !take(&p, &taken, now), " ");
    CHECK(finish(&p, &second_one, now, true) == PHOTO_DONE && !p.waiting && !p.busy, " ");
  }
  all_settled();
  // 任意顺序：每个请求恰好一个结果，都不超过自己的期限太多
  srand(1);
  for (int run = 0; run < 2000; run++) {
    p = (struct photos){0};
    pressed = 0;
    const int bad = rand() % 101, slow = rand() % 3 ? 0 : 8;                     // 交付失败的机会，百分之几；每次交付期间又按下几次
    photos_open(&p);
    for (int i = 0; i < 300; i++) {
      now += 33 * ms;
      if (!(rand() % 10)) want(&p, now);
      expire(&p, now);
      if (!(rand() % 4)) now += (uint64_t)(rand() % 300) * ms;                   // 转换用了多久
      if (!take(&p, &taken, now)) continue;
      for (int more = slow ? rand() % slow : 0; more; more--) want(&p, now);
      if (!(rand() % 50)) { photos_close(&p); expire(&p, now); if (rand() % 2) want(&p, now); photos_open(&p); }
      finish(&p, &taken, now, rand() % 100 >= bad);
    }
    photos_close(&p);
    expire(&p, now);
    CHECK(!want(&p, now), "closed");
    all_settled();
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

// 传感器按 source_rate 拍，时钟偏差 off 百万分之几。挑出来的画面间隔要均匀，录像的判断也不能说缺了画面
static void pacing(void) {
  const uint32_t rates[] = {15000, 20000, 23976, 24000, 25000, 29970, 30000, 60000, 14000, 12000, 10000, 7500, 5000, 2000, 1000, 0};
  for (unsigned i = 0; i < sizeof(rates) / sizeof(*rates); i++)
    for (int off = -500; off <= 500; off += 250) {
      const uint32_t rate = rates[i], source = source_rate(rate), wanted = rate && rate < 30000 ? rate : 30000;
      CHECK(source >= RATE_LEAST && source <= RATE_MOST && source % wanted == 0, "rate %u from %u", rate, source);
      struct pace p = {0};
      struct meter m = {0};
      struct rhythm r = {0};
      uint32_t taken = 0;
      uint64_t before = 0, widest = 0, narrowest = UINT64_MAX;
      const double period = 1e12 / source * (1 + off / 1e6);
      const uint32_t frames = source / 10;         // 100 秒
      for (uint32_t frame = 1; frame <= frames; frame++) {
        const uint64_t at = jitter(second + (uint64_t)(frame * period));
        meter_add(&m, at, frame);                  // 每一张都量，所以量到的是传感器的帧率，不是挑过之后的
        if (!pace_take(&p, at, rate)) continue;
        rhythm_add(&r, (int64_t)at);
        if (before && at - before > widest) widest = at - before;
        if (before && at - before < narrowest) narrowest = at - before;
        before = at;
        taken++;
      }
      CHECK(taken >= wanted / 10 - 1 && taken <= wanted / 10 + 1, "rate %u: %u frames", rate, taken);
      CHECK(widest - narrowest <= 6 * ms, "rate %u: %llu to %llu us", rate, (unsigned long long)narrowest / 1000, (unsigned long long)widest / 1000);
      CHECK(!r.missing && !rhythm_tail(&r), "rate %u: %u missing", rate, r.missing);
      CHECK(m.period > (uint64_t)period - 2 * ms && m.period < (uint64_t)period + 2 * ms, "rate %u: period %llu us", rate, (unsigned long long)m.period / 1000);
    }
  // 中途停了 5 秒：之后不会补发
  struct pace p = {0};
  pace_take(&p, second, 10000);
  CHECK(pace_take(&p, 6 * second, 10000) && !pace_take(&p, 6 * second + 50 * ms, 10000) && pace_take(&p, 6 * second + 100 * ms, 10000), "after a pause");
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
  CHECK(!r.missing && r.unclear == 100, "%u missing, %u unclear after a slower part", r.missing, r.unclear);     // 也可能是每隔一张缺一张
  // 变慢到 1.6 倍不是整数倍，只能是帧率变了
  r = (struct rhythm){0};
  for (int i = 0, t = 0; i < 300; i++) rhythm_add(&r, (t += i / 100 == 1 ? 16 : 10) * (int64_t)(3 * ms));
  CHECK(!r.missing && !r.unclear, "%u missing, %u unclear at 1.6 times", r.missing, r.unclear);
  // 报告里的情况：缺第 100 和 102 帧。连着两个间隔都是两倍，像是降了帧率：分不清，但不能说一张也没有缺
  r = (struct rhythm){0};
  for (int i = 0; i < 300; i++) if (i != 100 && i != 102) rhythm_add(&r, i * (int64_t)second / 30);
  CHECK(!r.missing && r.unclear == 2, "%u missing, %u unclear", r.missing, r.unclear);
  // 任意地缺：缺了的不是算在缺，就是算在分不清，一张不多，一张不少
  for (int run = 0; run < 3000; run++) {
    uint32_t lost = 0;
    const int bad = rand() % 45;                             // 再多时会连着缺十几张，抖动使张数取整后差一张
    r = (struct rhythm){0};
    for (int i = 0; i < 400; i++) {
      if (i > 9 && rand() % 100 < bad) lost++;
      else { rhythm_add(&r, (int64_t)jitter(second + (uint64_t)i * second / 30)); if (i < 399) continue; }
      if (i < 399) continue;
      const uint32_t end = rhythm_tail(&r);
      uint32_t after = 0;                        // 最后一张之后缺的看不到
      for (int64_t t = r.last; t + (int64_t)second / 60 < (int64_t)(second + 399 * second / 30); t += (int64_t)second / 30) after++;
      CHECK(r.missing + r.unclear + end + after == lost, "%u missing, %u unclear, %u and %u at the end instead of %u", r.missing, r.unclear, end, after, lost);
    }
  }
  // 缺的正好在最后：没有下一个间隔可以对照，单独给出
  r = (struct rhythm){0};
  for (int i = 0; i < 100; i++) rhythm_add(&r, (i + (i == 99 ? 2 : 0)) * (int64_t)second / 30);
  CHECK(!r.missing && rhythm_tail(&r) == 2, "%u at the end", rhythm_tail(&r));
}

// 间隔一长一短，抵消之后还是原来的帧期：第奇数张（或偶数张）晚 18 毫秒。到得不均匀，但一张也没有缺
static void uneven(void) {
  const uint32_t period = 33333333;
  for (uint32_t odd = 0; odd < 2; odd++) for (int shaken = 0; shaken < 2; shaken++) for (uint64_t late = 9; late <= 18; late += 9) {
    struct supply s = {0};
    struct rhythm r = {0};
    for (uint32_t i = 0; i < 300; i++) {
      const uint64_t at = second + (uint64_t)i * period + (i % 2 == odd ? late * ms : 0);
      supply_add(&s, shaken ? jitter(at) : at, i + 1, period, period);
      rhythm_add(&r, (int64_t)(shaken ? jitter(at) : at));
    }
    supply_end(&s);
    CHECK(!s.unread && !s.absent && !s.unclear && (late < 18 || s.uneven >= 145), "%llu ms: %u unread, %u absent, %u unclear, %u uneven", (unsigned long long)late, s.unread, s.absent, s.unclear, s.uneven);
    CHECK(!r.missing && !r.unclear && !rhythm_tail(&r) && (late < 18 || r.uneven >= 145), "%llu ms: %u missing, %u unclear, %u at the end, %u uneven", (unsigned long long)late, r.missing, r.unclear,
          rhythm_tail(&r), r.uneven);
  }
  // 每一张都随意地晚，最多 20 毫秒
  for (int run = 0; run < 200; run++) {
    struct supply s = {0};
    for (uint32_t i = 0; i < 300; i++) supply_add(&s, second + (uint64_t)i * period + (uint64_t)(rand() % 20000) * 1000, i + 1, period, period);
    supply_end(&s);
    CHECK(!s.unread && !s.absent && !s.unclear, "%u absent, %u unclear", s.absent, s.unclear);
  }
}

// 从内核收到的画面：有编号，也知道传感器的帧期。只有编号跳过的才是确定缺了的
static void supply(void) {
  const uint32_t period = 33333333, slow = 66666666;
  // 没有收到第 100 和 102 帧，编号连续；另有第 200、201 帧收到了却没有读，编号不连续；最开始的 5 帧也没有读
  struct supply s = {0};
  uint32_t sequence = 0, read = 0;
  for (uint32_t i = 0; i < 300; i++) {
    if (i == 100 || i == 102) continue;
    sequence++;
    if (i < 5 || i == 200 || i == 201) continue;
    supply_add(&s, jitter(second + (uint64_t)i * period), sequence, period, period);
    read++;
  }
  supply_end(&s);
  CHECK(s.first == 5 && s.unread == 2 && s.absent == 2 && !s.unclear && !s.uneven, "%u at the start, %u unread, %u absent, %u unclear, %u uneven", s.first, s.unread, s.absent, s.unclear, s.uneven);
  CHECK(s.first + s.unread == sequence - read, "the kernel counts %u", sequence - read);      // 内核记的丢弃就是这两样之和，见 CameraService.cpp
  // 任意地缺，两种都有。编号能说明的一张不差
  for (int run = 0; run < 1000; run++) {
    uint32_t absent = 0, unread = 0;
    s = (struct supply){0};
    sequence = 0;
    for (int i = 0; i < 400; i++) {
      const int fate = i && i < 390 ? rand() % 100 : 99;
      if (fate < 4) { absent++; continue; }
      sequence++;
      if (fate < 8) { unread++; continue; }
      supply_add(&s, jitter(second + (uint64_t)i * period), sequence, period, period);
    }
    supply_end(&s);
    CHECK(!s.first && s.unread == unread && s.absent == absent && !s.unclear, "%u of %u unread, %u of %u absent, %u unclear", s.unread, unread, s.absent, absent, s.unclear);
  }
  // 帧期按范围给出。真正生效的那一帧可以比内核以为的早两帧到晚一帧，都不能说缺了
  for (int early = -1; early <= 2; early++) for (int back = 0; back < 2; back++) {
    uint64_t at = second;
    s = (struct supply){0};
    for (int i = 0; i < 200; i++) {
      const bool applied = i >= 100 - early;                               // 这一帧的长短已经是新的
      const uint32_t was = back ? slow : period, is = back ? period : slow;
      supply_add(&s, jitter(at), (uint32_t)i + 1, i < 98 ? was : i <= 100 ? period : is, i < 98 ? was : i <= 100 ? slow : is);
      at += applied ? is : was;
    }
    supply_end(&s);
    CHECK(!s.absent && s.unclear <= 5, "early %d: %u absent, %u unclear", early, s.absent, s.unclear);
  }
  // 正在改变时缺一帧：两种解释都说得通，记成分不清；之后再缺，按最长的帧期也缺
  s = (struct supply){0};
  uint64_t at = second;
  supply_add(&s, at, 1, period, period);
  supply_add(&s, at += 2 * (uint64_t)period, 2, period, slow);
  for (uint32_t i = 3; i < 10; i++) supply_add(&s, at += slow, i, slow, slow);
  CHECK(!s.absent && s.unclear && s.unclear <= 2, "%u absent, %u unclear", s.absent, s.unclear);
  const uint32_t before = s.unclear;
  supply_add(&s, at += 2 * (uint64_t)slow, 10, slow, slow);
  for (uint32_t i = 11; i < 20; i++) supply_add(&s, at += slow, i, slow, slow);
  CHECK(s.absent == 1 && s.unclear == before, "%u absent, %u unclear", s.absent, s.unclear);
  // 最后一个间隔变长：后面没有画面可以对照
  supply_add(&s, at += 2 * (uint64_t)slow, 20, slow, slow);
  supply_end(&s);
  CHECK(s.absent == 1 && s.unclear == before + 1, "%u absent, %u unclear at the end", s.absent, s.unclear);
}

int main(void) {
  uneven();
  supply();
  photos();
  feeding();
  pacing();
  rhythm();
  puts(failures ? "FAILED" : "all checks passed");
  return failures != 0;
}
