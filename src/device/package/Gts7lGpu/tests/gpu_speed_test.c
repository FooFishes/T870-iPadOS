// 用上游真正的消息队列（AdrenoHfi.c）、真正的温控规则（PowerLogic.c）和一个模拟的 GMU 检查 GpuSpeed.c：
// GMU 拒绝、迟到、不回答或者不取请求时，频率最终跟得上，记录的档位和实际一致，期间由处理器代偿。编译方法见 run.sh
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
// 上游的文件只接受 AArch64，屏障指令在电脑上去掉。模拟的 GMU 和驱动在同一个线程里，不需要屏障
#ifndef __aarch64__
#define __aarch64__ 1
#endif
#define __asm__ if (0) asm
#include "AdrenoHfi.c"
#undef __asm__
#include "../GpuCore.h"
#include "../GpuSpeed.h"
#include "../../Gts7lPower/PowerLogic.h"

static unsigned checks, failures;
static void check(bool ok, const char *what) { checks++; if (!ok && failures++ < 20) printf("失败：%s\n", what); }

static const unsigned kilohertz[] = {0, 305000, 400000, 441600, 490000, 525000, 587000, 670000};

// 模拟的 GMU：按顺序处理第一个队列里的请求，回答放进第二个队列
enum fate { Agree, Refuse, Late, Lost, LateRefuse, Lie, Garbage };
static struct {
  _Alignas(4096) uint32_t shared[4096];
  unsigned level;                    // 真正的档位
  uint64_t ms, busyUntil;            // 时间；在这之前不取请求
  enum fate fates[8];                // 接下来几条请求的结果，之后都答应
  unsigned fate, requests, most;     // 收到过几条；同时在队列里的最多几条
  struct { uint64_t at; uint32_t header, error; unsigned level; } later[64];
  unsigned waiting;
  bool noClock;                      // 测不了频率
  uint64_t blindUntil;               // 在这之前测不了频率
  unsigned measurements;
} gmu;

static void answer(uint32_t request, uint32_t error) {
  uint32_t *v = gmu.shared + 6 + 12, *data = gmu.shared + 2048, at = v[11];
  data[at] = 126 | 3 << 8;
  data[(at + 1) & 1023] = request;
  data[(at + 2) & 1023] = error;
  data[(at + 3) & 1023] = 0xfafafafa;
  v[11] = (at + 4) & 1023;
}
static void gmuRun(void) {
  gmu.ms++;
  for (unsigned i = 0; i < gmu.waiting;) {
    if (gmu.later[i].at > gmu.ms) { i++; continue; }
    if (gmu.later[i].level) gmu.level = gmu.later[i].level;
    answer(gmu.later[i].header, gmu.later[i].error);
    memmove(gmu.later + i, gmu.later + i + 1, (--gmu.waiting - i) * sizeof gmu.later[0]);
  }
  uint32_t *v = gmu.shared + 6, *data = gmu.shared + 1024;
  const unsigned queued = ((v[11] - v[10]) & 1023) / 4;
  if (queued > gmu.most) gmu.most = queued;
  if (gmu.ms < gmu.busyUntil) return;
  while (v[10] != v[11]) {
    const uint32_t at = v[10], header = data[at];
    const unsigned wanted = data[(at + 2) & 1023];
    check((header & 255) == 30 && (header >> 8 & 255) == 4 && data[(at + 1) & 1023] == 1 && wanted >= 1 && wanted <= 7, "请求的格式");
    v[10] = (at + 4) & 1023;
    gmu.requests++;
    const enum fate fate = gmu.fate < 8 ? gmu.fates[gmu.fate++] : Agree;
    if (fate == Agree) { gmu.level = wanted; answer(header, 0); }
    else if (fate == Refuse) answer(header, 0x80000001);
    else if (fate == Lie) answer(header, 0);
    else if (fate == Garbage) { gmu.shared[6 + 12] = 99; }
    else if (fate == Late || fate == LateRefuse) {
      gmu.later[gmu.waiting].at = gmu.ms + 2500;
      gmu.later[gmu.waiting].header = header;
      gmu.later[gmu.waiting].error = fate == LateRefuse ? 0x80000001 : 0;
      gmu.later[gmu.waiting++].level = fate == LateRefuse ? 0 : wanted;
    }
  }
}
static int waitOne(void *cookie) { (void)cookie; gmuRun(); return 0; }
static int notify(void *cookie) { (void)cookie; return 0; }
static unsigned measured(void) {
  gmu.measurements++;
  return gmu.noClock || gmu.ms < gmu.blindUntil ? 0 : kilohertz[gmu.level] - 100 + (unsigned)(gmu.ms % 200);
}

static AdrenoHfi hfi;
static struct gpu_speed speed;
static struct throttle heat;
static int processor;                // 处理器降了几档
static bool asleep;                  // GMU 睡着，或者状态读错了
static uint64_t trusted;             // 在这之前，温控可以认为图形核心的频率跟得上
static bool follows(void) { return gmu.ms < trusted; }

static void boot(void) {
  memset(&gmu, 0, sizeof gmu);
  gmu.ms = 1000;   // 启动图形核心时，开机至少已经过了一会儿
  memset(&speed, 0, sizeof speed);
  memset(&heat, 0, sizeof heat);
  processor = 0;
  trusted = 0;
  asleep = false;
  check(AdrenoHfiInitializeStopped(&hfi, gmu.shared, sizeof gmu.shared, 0x60000000, NULL, notify) == AdrenoHfiSuccess, "队列");
  gmu.level = speed.current = 7;
  speed.hfi = &hfi;
  speed.wait = waitOne;
  speed.clock = measured;
  speed.bandwidth = 1;
}
// 过一秒。温控的部分和 Gts7lPower.cpp 的 watchHeat 一样，图形核心的部分和 Gts7lGpu.cpp 的 followReduction 一样
static void second(int celsius) {
  const int most = 6;
  throttle_gpu(&heat, celsius * 10, most);
  gpu_speed_step(&speed, gpu_reduced_speed(7, heat.gpu), !asleep, gmu.ms);
  trusted = gpu_speed_trusted_until(&speed, gmu.ms);
  processor = throttle_step(&heat, 500, heat.gpu < most && follows() ? INT_MIN : celsius * 10, 450, 16);
  for (unsigned i = 0; i < 1000; i++) gmuRun();
}

// 报告里的情况：96 度持续 20 秒，第一条或第二条消息失败，然后冷却 60 秒
static void episodes(void) {
  for (enum fate fate = Agree; fate <= Lie; fate++)
    for (unsigned which = 0; which < 3; which++)
      for (unsigned blind = 0; blind < 2; blind++) {
        boot();
        gmu.fates[which] = fate;
        gmu.noClock = blind;
        if (blind && fate == Lie) continue;        // 测不了频率时，只能相信 GMU
        for (unsigned i = 0; i < 20; i++) second(96);
        check(gmu.level == 1 && speed.current == 1, "失败一次以后仍然降下来");
        for (unsigned i = 0; i < 60; i++) second(60);
        check(gmu.level == 7 && speed.current == 7 && !processor, "冷却以后都恢复");
        check(gmu.most <= 1 && gmu.requests < 24, "请求不积压");
      }
}

// 一直降不下来：由处理器代偿，请求的次数有限；以后恢复
static void compensation(void) {
  for (unsigned kind = 0; kind < 3; kind++) {
    boot();
    if (kind == 0) for (unsigned i = 0; i < 8; i++) gmu.fates[i] = Refuse;
    if (kind == 1) for (unsigned i = 0; i < 8; i++) gmu.fates[i] = Lost;
    if (kind == 2) gmu.busyUntil = 900000;
    unsigned late = 0;
    for (unsigned i = 1; i <= 60; i++) {
      second(96);
      if (i > 6 && !processor) late++;
      check(speed.current == gmu.level, "记录的档位就是实际的档位");
    }
    check(!late, "几秒以内由处理器代偿");
    check(processor == 16 && gmu.level == 7, "图形核心降不下来");
    check(gmu.most <= 1 && gmu.requests <= 8, "没有回答时不接着发");
    for (unsigned i = 0; i < 2000; i++) second(96);
    check(gmu.level == 1 && speed.current == 1, "GMU 恢复以后降下来");
    for (unsigned i = 0; i < 200; i++) second(60);
    check(gmu.level == 7 && speed.current == 7 && !processor && follows(), "冷却以后都恢复");
  }
  // 复核里的情况：连续拒绝很久。一直热着，以后也要偶尔再问，否则 GMU 恢复了也不知道
  boot();
  gmu.fates[0] = Refuse;
  for (unsigned i = 0; i < 1200; i++) { gmu.fate = 0; second(96); }
  const unsigned before = gmu.requests;
  for (unsigned i = 0; i < 3600; i++) { gmu.fate = 0; second(96); }
  check(gmu.requests - before >= 30 && gmu.requests - before <= 70 && processor == 16 && speed.current == 7, "一小时问几十次，由处理器代偿");
  gmu.fates[0] = Agree;
  for (unsigned i = 0; i < 70; i++) second(96);
  check(speed.current == 1 && gmu.level == 1, "GMU 恢复以后一分钟左右就降下来");
}

// 复核里的情况：先 90 度，再一直 80 度。GMU 答应了，其实没有变，而第一次又测不了频率
static void unconfirmed(void) {
  for (unsigned blind = 1; blind <= 60; blind += 7) {
    boot();
    gmu.fates[0] = Lie;
    gmu.blindUntil = gmu.ms + blind * 1000;
    second(90);
    const unsigned goal = speed.goal;
    check(goal < 7 && gmu.level == 7, "要求降档，实际没有变");
    for (unsigned i = 0; i < blind + 30; i++) second(80);
    check(gmu.level == goal && speed.current == goal, "能测以后发现没有变，重新请求");
    const unsigned enough = gmu.measurements;
    for (unsigned i = 0; i < 600; i++) second(80);
    check(gmu.measurements > enough && gmu.measurements <= enough + 2 * 11, "核实以后一分钟才测一次");
    // 频率自己变回去了，没有人告诉我们
    const unsigned asked = gmu.requests;
    gmu.level = 7;
    for (unsigned i = 0; i < 65; i++) second(80);
    check(gmu.level == goal && speed.current == goal && gmu.requests == asked + 1, "一分钟左右发现并改回来");
  }
  // 一直测不了：不能长期当作已经降下来，温度再高时处理器也要降
  boot();
  gmu.noClock = true;
  gmu.fates[0] = Lie;
  second(86);
  check(follows(), "刚答应时先相信");
  for (unsigned i = 0; i < 40; i++) second(80);
  check(!follows() && !processor, "太久没有核实就不再相信");
  second(86);
  check(processor > 0, "这时处理器一起降");
  check(gmu.measurements < 20, "复测的次数不多");
}

// 复核里的情况：已经核实过，后来测不了了，频率又自己变了回去
static void blinded(void) {
  boot();
  for (unsigned i = 0; i < 60; i++) second(88);
  const unsigned goal = speed.goal;
  check(goal < 7 && speed.current == goal && !speed.unsure && follows(), "降下来，测清了");
  gmu.level = 7;
  gmu.blindUntil = gmu.ms + 75000;
  unsigned trustedFor = 0, corrected = 0;
  for (unsigned i = 0; i < 75; i++) { second(80); trustedFor += follows(); }
  check(trustedFor <= 60 + 30 && !follows(), "测不了以后，只再相信一小段时间");
  while (gmu.level == 7 && corrected < 100) { second(80); corrected++; }
  check(corrected <= 14 && gmu.level == goal && speed.current == goal, "又能测了，十几秒内改回来");
  second(80);
  check(follows(), "测清以后恢复信任");
  // 再也测不了
  gmu.noClock = true;
  for (unsigned i = 0; i < 95; i++) second(80);
  const unsigned before = gmu.measurements;
  for (unsigned i = 0; i < 600; i++) { second(80); check(!follows(), "一直测不了，一直不相信"); }
  check(gmu.measurements - before <= 61, "每十秒测一次，不会更多");
}

// 复核里的情况：很久都说没有醒着，其间频率自己变了回去
static void slept(void) {
  boot();
  for (unsigned i = 0; i < 5; i++) second(88);
  const unsigned goal = speed.goal;
  check(goal < 7 && speed.current == goal && follows(), "降下来，测清了");
  asleep = true;
  gmu.level = 7;
  const unsigned before = gmu.measurements, asked = gmu.requests;
  unsigned trustedFor = 0;
  for (unsigned i = 0; i < 115; i++) { second(80); trustedFor += follows(); }
  check(trustedFor <= 30 && !follows() && gmu.measurements == before && gmu.requests == asked, "没有醒着：不测，不请求，只再相信一小段时间");
  asleep = false;
  second(80);
  check(gmu.measurements > before && speed.current == 7, "醒来马上测");
  for (unsigned i = 0; i < 5; i++) second(80);
  check(gmu.level == goal && speed.current == goal && follows(), "几秒内改回来，恢复信任");
  // 只有一次读错：不影响
  asleep = true;
  second(80);
  asleep = false;
  second(80);
  check(follows() && speed.current == goal && !speed.unsure && gmu.level == goal, "偶尔一次没有影响");
}

// 温控按时间判断，和问了几次没有关系
static void stale(void) {
  boot();
  second(60);
  for (unsigned i = 0; i < 100; i++) check(follows(), "问很多次也不会变");
  for (unsigned i = 0; i < 6000; i++) gmuRun();
  check(!follows(), "图形核心的线程停了几秒，就不再相信");
  second(60);
  check(follows(), "继续以后恢复");
}

// 队列的内容坏了：不再发请求，处理器代偿
static void damaged(void) {
  boot();
  gmu.fates[0] = Garbage;
  for (unsigned i = 0; i < 30; i++) second(96);
  check(speed.broken && gmu.requests == 1 && processor == 16 && !follows(), "队列损坏以后停止");
}

// 不再等的请求后来又执行了：隔一阵实测一次，记录跟着改
static void surprise(void) {
  boot();
  gmu.fates[0] = Lost;
  second(86);
  for (unsigned i = 0; i < 14; i++) second(60);        // 已经不需要降，也就不会再发请求
  check(!speed.asked && speed.lost && gmu.requests == 1, "没有等到回答");
  gmu.level = 3;
  for (unsigned i = 0; i < 70; i++) second(60);
  check(speed.current == gmu.level && gmu.level == 7, "突然的变化也会发现并改回来");
}

static void mixed(void) {
  srand(5);
  for (unsigned run = 0; run < 300; run++) {
    boot();
    for (unsigned i = 0; i < 8; i++) gmu.fates[i] = rand() % 3 ? Agree : (enum fate)(rand() % (Lie + 1));
    int celsius = 70;
    unsigned hot = 0;
    for (unsigned i = 0; i < 240; i++) {
      if (i < 200) celsius += rand() % 9 - 4 + (celsius < 60) * 4 - (celsius > 98) * 4; else celsius = 60;
      if (rand() % 90 == 0) gmu.busyUntil = gmu.ms + (uint64_t)(rand() % 20000);
      second(celsius);
      hot = celsius >= 85 && gmu.level > gpu_reduced_speed(7, heat.gpu) ? hot + 1 : 0;
      if (hot > GPU_SPEED_GRACE / 1000 + 3) check(processor > 0, "降不下来又一直很热，处理器代偿");
      if (!speed.asked && !speed.lost) check(speed.current == gmu.level, "没有悬着的请求时，记录就是实际");
    }
    gmu.fate = 8;
    for (unsigned i = 0; i < 120; i++) second(60);
    check(gmu.level == 7 && speed.current == 7 && !processor && gmu.most <= 1, "最后都恢复");
  }
}

int main(void) {
  episodes();
  compensation();
  damaged();
  surprise();
  unconfirmed();
  blinded();
  slept();
  stale();
  mixed();
  printf("%s：%u 项检查，%u 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
