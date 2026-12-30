// 编译：gcc -Wall -Wextra -Werror -fsanitize=address,undefined -I.. cpu_governor_test.c ../CpuGovernor.c -lm
// 模拟几种负载，和固定最高频比较每一帧的完成时间。
// 假设：换档 200 微秒后生效；电压随频率从 0.6 V 线性升到 1.0 V；空闲的核心漏电相当于满载功耗的一成。耗电只能互相比较，不是实测值
#include "CpuGovernor.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("失败 %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)

enum { MS = 19200, STEP = MS / 100, DELAY = MS / 5, FRAME = MS * 25 / 3 };
static const uint16_t bigRows[] = {710, 825, 940, 1056, 1171, 1286, 1382, 1478, 1574, 1670, 1766, 1862, 1958, 2054, 2150, 2246, 2342, 2419};
static const uint16_t smallRows[] = {300, 403, 518, 614, 691, 787, 883, 979, 1075, 1171, 1248, 1344, 1420, 1516, 1612, 1708, 1804};
#define COUNT(a) (sizeof(a) / sizeof(*(a)))

// 一段要做的工作，work 的单位是 MHz × 毫秒：2419 表示以 2419 MHz 做 1 毫秒
struct job { uint64_t start; double work; enum governor_load load; uint8_t core; bool frame; };
struct result { int frames, late, changes, timers, awake; double worst, average, first, energy, mhz; };
static struct job jobs[20000];
static int jobCount;
static uint64_t touches[4000];
static int touchCount;

static void begin(void) { jobCount = touchCount = 0; }
static void add(double ms, double work, enum governor_load load, uint8_t core, bool frame) {
  jobs[jobCount++] = (struct job){(uint64_t)(ms * MS), work, load, core, frame};
}

// fixed 小于 0 时用调频，否则固定在这一档
static struct result simulate(const uint16_t *rows, unsigned count, unsigned interactive, double seconds, int fixed, unsigned reduced) {
  struct governor_domain d;
  governor_init(&d, rows, count, 3, interactive, MS, 1);
  d.reduced = reduced;
  struct result r = {0};
  double left[3] = {0}, busyRowTime = 0;
  int current[3] = {-1, -1, -1}, next[3] = {0};
  uint64_t deadline = governor_check(&d, 1), quantum[3] = {0}, switched = 0, end = (uint64_t)(seconds * 1000 * MS);
  unsigned speed = fixed >= 0 ? (unsigned)fixed : d.row, wanted = speed;
  int touch = 0;
  const double top = rows[count - 1];
  for (uint64_t now = STEP; now < end; now += STEP) {
    if (fixed < 0) {
      if (touch < touchCount && touches[touch] <= now) { touch++; deadline = governor_touch(&d, now); }
      if (deadline && now >= deadline) { r.timers++; if (current[0] < 0 && current[1] < 0 && current[2] < 0) r.awake++; deadline = governor_check(&d, now); }
    }
    for (int c = 0; c < 3; c++) {
      if (current[c] >= 0 && left[c] <= 0) {
        const struct job *job = &jobs[current[c]];
        if (job->frame) {
          const double time = (double)(now - job->start) / MS;
          if (!r.frames++) r.first = time;
          r.average += time;
          if (time > r.worst) r.worst = time;
          if (time > 25.0 / 3) r.late++;
        }
        current[c] = -1;
        if (fixed < 0) deadline = governor_switch(&d, (unsigned)c, GOVERNOR_IDLE, now);
      }
      if (current[c] < 0) {
        while (next[c] < jobCount && jobs[next[c]].core != c) next[c]++;
        if (next[c] < jobCount && jobs[next[c]].start <= now) {
          current[c] = next[c]++;
          left[c] = jobs[current[c]].work;
          quantum[c] = now + 10 * MS;
          if (fixed < 0) deadline = governor_switch(&d, (unsigned)c, jobs[current[c]].load, now);
        }
      } else if (now >= quantum[c]) {
        quantum[c] = now + 10 * MS;
        if (fixed < 0) deadline = governor_check(&d, now);
      }
    }
    if (fixed < 0) {
      if (d.row != wanted) { wanted = d.row; switched = now; r.changes++; }
      if (now >= switched + DELAY) speed = wanted;
    }
    const double mhz = rows[speed], volt = 0.6 + 0.4 * (mhz - rows[0]) / (top - rows[0]);
    for (int c = 0; c < 3; c++) {
      if (current[c] >= 0) { left[c] -= mhz * STEP / MS; r.energy += mhz / top * volt * volt * STEP; busyRowTime += STEP; r.mhz += mhz * STEP; }
      r.energy += 0.1 * volt * volt * STEP;
    }
  }
  if (r.frames) r.average /= r.frames;
  if (busyRowTime > 0) r.mhz /= busyRowTime;
  r.energy /= (double)end;
  if (fixed < 0) CHECK(d.row < count);
  return r;
}

static void print(const char *name, struct result r) {
  printf("  %-10s 帧 %4d，第一帧 %5.2f ms，平均 %5.2f，最长 %5.2f，超过 8.33 ms 的 %3d；相对耗电 %.3f，忙时平均 %4.0f MHz，换档 %5d，定时器 %5d（空闲时 %d）\n", name, r.frames, r.first,
         r.average, r.worst, r.late, r.energy, r.mhz, r.changes, r.timers, r.awake);
}

static struct result compare(const char *title, double seconds, struct result *fixed) {
  printf("%s\n", title);
  *fixed = simulate(bigRows, COUNT(bigRows), 1574, seconds, COUNT(bigRows) - 1, 0);
  const struct result governed = simulate(bigRows, COUNT(bigRows), 1574, seconds, -1, 0);
  print("固定最高", *fixed);
  print("跟随负载", governed);
  return governed;
}

static void idle(void) {
  begin();
  // 每 50 毫秒一次内核的小事，每秒一次界面更新（时钟）
  for (int i = 0; i < 600; i++) {
    add(i * 50.0 + 3, 300, GOVERNOR_NORMAL, 0, false);
    if (i % 20 == 10) add(i * 50.0 + 20, 3000, GOVERNOR_HIGH, 1, true);
  }
  struct result fixed, r = compare("空闲 30 秒", 30, &fixed);
  CHECK(r.energy < fixed.energy * 0.6);
  CHECK(r.worst < 8.33);
  CHECK(r.awake < 30 * 40);
}

static void scrolling(void) {
  begin();
  srand(1);
  for (int burst = 0; burst < 6; burst++) {
    const double start = 1000 + burst * 3000;
    for (int i = 0; i < 240; i++) {
      const double at = start + i * 25.0 / 3;
      if (i < 120) touches[touchCount++] = (uint64_t)((at - 2) * MS);     // 前一秒手指在屏幕上，后一秒惯性
      add(at, 3000 + rand() % 5000, GOVERNOR_HIGH, 0, true);
      add(at + 1, 1500 + rand() % 1500, GOVERNOR_HIGH, 1, false);
    }
  }
  struct result fixed, r = compare("滚动 6 次，每次 2 秒 120 Hz，间隔 1 秒", 19, &fixed);
  CHECK(r.late == 0 && fixed.late == 0);
  CHECK(r.first < fixed.first + 1.5);
  CHECK(r.worst < 8.33);
  CHECK(r.energy < fixed.energy * 0.95);
}

// 没有触摸预告、每一帧几乎占满的情况：第一帧会晚一点，之后不能再晚
static void heavy(void) {
  begin();
  for (int burst = 0; burst < 10; burst++)
    for (int i = 0; i < 60; i++) add(500 + burst * 1000 + i * 25.0 / 3, 2419 * 7, GOVERNOR_HIGH, 0, true);
  struct result fixed, r = compare("很重的帧：最高频也要 7 毫秒，没有触摸预告", 11, &fixed);
  CHECK(fixed.late == 0);
  CHECK(r.first < fixed.first + 1.5);
  CHECK(r.late <= 10);
}

static void sustained(void) {
  begin();
  add(500, 2419 * 5000.0, GOVERNOR_NORMAL, 0, true);
  struct result fixed, r = compare("持续 5 秒的普通计算", 7, &fixed);
  CHECK(r.worst < fixed.worst + 20);
  begin();
  add(500, 2419 * 200.0, GOVERNOR_HIGH, 0, true);
  r = compare("打开应用：200 毫秒的界面工作", 2, &fixed);
  CHECK(r.worst < fixed.worst + 1.5);
  printf("持续计算，过热时降 5 档\n");
  r = simulate(bigRows, COUNT(bigRows), 1574, 2, -1, 5);
  print("跟随负载", r);
  CHECK(r.mhz <= bigRows[COUNT(bigRows) - 1 - 5]);

  begin();
  for (int i = 0; i < 100; i++) add(100 + i * 20, 1804 * 1.0, GOVERNOR_LOW, (uint8_t)(i % 3), false);
  printf("小核上的后台任务，占用约 5%%\n");
  print("固定最高", simulate(smallRows, COUNT(smallRows), 1344, 3, COUNT(smallRows) - 1, 0));
  r = simulate(smallRows, COUNT(smallRows), 1344, 3, -1, 0);
  print("跟随负载", r);
  CHECK(r.mhz < 1000);
}

// 借用大核的后台任务不超过交互档；同时有别的线程时不受限制
static void borrowed(void) {
  struct governor_domain d;
  governor_init(&d, bigRows, COUNT(bigRows), 3, 1574, MS, 1000);
  d.background = d.interactive;
  uint64_t now = 1000;
  governor_switch(&d, 0, GOVERNOR_LOW, now);
  for (int i = 0; i < 100; i++) governor_check(&d, now += 2 * MS);
  CHECK(d.mhz[d.row] == 1574);
  governor_switch(&d, 1, GOVERNOR_NORMAL, now);
  for (int i = 0; i < 20; i++) governor_check(&d, now += 2 * MS);
  CHECK(d.row == d.rows - 1);
}

// 全部空闲以后应当很快停在最低档，不再要求定时器
static void rest(void) {
  struct governor_domain d;
  governor_init(&d, bigRows, COUNT(bigRows), 3, 1574, MS, 1000);
  uint64_t now = 1000, next = governor_switch(&d, 0, GOVERNOR_HIGH, now);
  CHECK(d.row == COUNT(bigRows) - 1);
  now += MS;
  next = governor_switch(&d, 0, GOVERNOR_IDLE, now);
  int count = 0;
  while (next && count < 100) { CHECK(next > now); now = next; next = governor_check(&d, now); count++; }
  CHECK(next == 0 && d.row == 0 && count <= 4);
  CHECK(now < 1000 + 60 * MS);
  // 高优先级线程一来就升，不等定时器
  governor_switch(&d, 2, GOVERNOR_HIGH, now += 1000 * MS);
  CHECK(d.mhz[d.row] == 1574);
  governor_switch(&d, 2, GOVERNOR_IDLE, now += MS / 10);
  governor_check(&d, now += 1000 * MS);
  CHECK(d.row == 0);
  next = governor_touch(&d, now);
  CHECK(d.mhz[d.row] == 1574 && next >= now + 100 * MS);
}

static void random_events(void) {
  srand(2);
  for (int round = 0; round < 200; round++) {
    const bool big = rand() % 2;
    struct governor_domain d;
    governor_init(&d, big ? bigRows : smallRows, big ? COUNT(bigRows) : COUNT(smallRows), 1 + (unsigned)rand() % 4, 1500, MS, 5000);
    uint64_t now = 5000, next = governor_check(&d, now);
    bool sane = true;
    for (int i = 0; i < 2000; i++) {
      now += (uint64_t)rand() % (rand() % 10 ? MS / 4 : 60 * MS);
      // 别的核心的时间戳可能稍早
      const uint64_t at = now - (uint64_t)rand() % 100;
      switch (rand() % 8) {
        case 0: next = governor_touch(&d, at); break;
        case 1: d.reduced = (unsigned)rand() % 25; /* fallthrough */
        case 2: next = governor_check(&d, at); break;
        default: next = governor_switch(&d, (unsigned)rand() % d.cores, (enum governor_load)(rand() % 4), at);
      }
      const unsigned top = d.rows - 1 > d.reduced + 1 ? d.rows - 1 - d.reduced : 1;
      sane = sane && d.row <= top && (next == 0 || next > at) && next < at + 200 * MS;
      bool high = false;
      for (unsigned c = 0; c < d.cores; c++) high = high || d.core[c].running == GOVERNOR_HIGH;
      if (high) sane = sane && d.row >= (d.interactive < top ? d.interactive : top);
    }
    CHECK(sane);
  }
}

static void tables(void) {
  CHECK(governor_row(bigRows, COUNT(bigRows), 0) == 0 && governor_row(bigRows, COUNT(bigRows), 711) == 1);
  CHECK(governor_row(bigRows, COUNT(bigRows), 9999) == COUNT(bigRows) - 1);
  CHECK(governor_cache_mhz(true, 710) == 614 && governor_cache_mhz(true, 1574) == 1228 && governor_cache_mhz(true, 2419) == UINT16_MAX);
  CHECK(governor_cache_mhz(false, 300) == 300 && governor_cache_mhz(false, 1344) == 1132 && governor_cache_mhz(false, 1804) == UINT16_MAX);
  CHECK(!governor_wants_memory(1286) && governor_wants_memory(1382));
}

// 内存带宽：定时器、线程和硬件都是假的，决策是真的。
// 大核的频率按 Performance.cpp 的做法改变需要：要快时马上来，要慢时等 200 毫秒
static uint64_t clockNow, alarmAt;
static bool wants, level;                     // 大核的需要；硬件实际在哪一档
static int requests, refusals, broken;        // 发出的次数；接下来还要拒绝几次；拒绝时已经降下了一部分
static bool memory_wanted(void) { return wants; }
static int memory_request(bool fast) {
  requests++;
  clockNow += MS / 20;
  if (refusals < 0) return -1;
  if (refusals) { refusals--; if (broken) level = false; return 0; }
  level = fast;
  return 1;
}
static uint64_t memory_clock(void) { return clockNow; }
static struct governor_memory fresh(void) {
  clockNow = 1000 * MS; alarmAt = 0; requests = refusals = broken = 0; wants = level = true;
  return (struct governor_memory){.millisecond = MS, .wanted = memory_wanted, .request = memory_request, .clock = memory_clock};
}
static void frequency(struct governor_memory *m, unsigned mhz) {
  if (governor_wants_memory(mhz) == wants) return;
  wants = !wants;
  alarmAt = clockNow + (wants ? 0 : 200 * MS);
  (void)m;
}
static void pass(struct governor_memory *m, double ms) {
  const uint64_t end = clockNow + (uint64_t)(ms * MS);
  while (alarmAt && alarmAt <= end) {
    if (clockNow < alarmAt) clockNow = alarmAt;
    alarmAt = 0;
    if (governor_memory_settled(m)) continue;
    const uint64_t next = governor_memory_run(m);
    if (next) alarmAt = next;
  }
  if (clockNow < end) clockNow = end;
}

static void bandwidth(void) {
  struct governor_memory m = fresh();
  CHECK(!governor_memory_run(&m) && requests == 1 && m.confirmed == GOVERNOR_MEMORY_FAST);
  frequency(&m, 800); pass(&m, 300);
  CHECK(!level && governor_memory_settled(&m) && requests == 2);
  // 升档时第一次请求失败，之后一直是高负载，需要不再改变
  refusals = 1;
  frequency(&m, 1574);
  for (int i = 0; i < 10000; i++) { frequency(&m, i % 2 ? 1574 : 2300); pass(&m, 1); }
  CHECK(level && requests == 4 && governor_memory_settled(&m) && !m.failures && m.refused == 1);

  // 启动时第一次请求就失败，之后仍然跟随
  m = fresh(); level = false; refusals = 1;
  alarmAt = governor_memory_run(&m);
  CHECK(alarmAt > clockNow && !m.unusable);
  pass(&m, 100);
  CHECK(level && requests == 2);
  for (int i = 0; i < 100; i++) { frequency(&m, i % 2 ? 1574 : 800); pass(&m, 300); CHECK(level == wants); }

  // 降档失败时可能已经降了一部分，之后又需要快的：不能以为还在快的一档
  m = fresh();
  governor_memory_run(&m);
  refusals = broken = 1;
  frequency(&m, 800); pass(&m, 201);
  CHECK(!level && requests == 2 && !governor_memory_settled(&m));
  frequency(&m, 1574); pass(&m, 100);
  CHECK(level && governor_memory_settled(&m));

  // 一直失败，负载也不变：先逐次放慢，然后每半分钟只试一次
  m = fresh(); refusals = 1000000; level = false;
  alarmAt = governor_memory_run(&m);
  pass(&m, 10000);
  CHECK(requests == GOVERNOR_MEMORY_TRIES);
  pass(&m, 600000);
  CHECK(requests >= GOVERNOR_MEMORY_TRIES + 19 && requests <= GOVERNOR_MEMORY_TRIES + 21);
  // 硬件恢复以后，负载仍然不变也会得到需要的带宽，之后不再请求
  refusals = 0;
  pass(&m, GOVERNOR_MEMORY_PROBE + 100);
  CHECK(level && governor_memory_settled(&m) && !m.failures && !alarmAt);

  // 一直失败而负载不断改变：不比每 2 秒一次更密；恢复以后，负载改变时马上再试
  m = fresh(); refusals = 1000000;
  alarmAt = governor_memory_run(&m);
  pass(&m, 10000);
  const int before = requests;
  for (int i = 0; i < 10000; i++) { frequency(&m, i % 2 ? 1574 : 800); pass(&m, 1); }
  CHECK(requests <= before + 6 && requests > before);
  refusals = 0;
  frequency(&m, 1574); pass(&m, 2500);
  frequency(&m, 800); pass(&m, 2500);
  CHECK(governor_memory_settled(&m) && !level && !m.failures);

  // 本机不能用：不再问
  m = fresh(); refusals = -1;
  CHECK(!governor_memory_run(&m) && m.unusable && governor_memory_settled(&m) && !governor_memory_run(&m) && requests == 1);
}

int main(void) {
  bandwidth();
  tables();
  rest();
  borrowed();
  idle();
  scrolling();
  heavy();
  sustained();
  random_events();
  printf("%d 项检查，%d 项失败\n", checks, failures);
  return failures != 0;
}
