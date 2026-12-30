// 编译：gcc -c PanelLink.c && g++ -std=c++17 -Wall -Wextra -fsanitize=address,undefined tests/backlight_state_test.cpp PanelLink.o
#include <cstdio>
#include "../BacklightState.h"

namespace {
unsigned checks, failed;
void expect(bool ok, const char *what) { checks++; if (!ok) { failed++; printf("失败：%s\n", what); } }

// 一块模拟的面板：busyUntil 之前不接受命令。时间只在这里前进
struct Bench {
  BacklightState state = {};
  uint64_t now = 1000000, busyUntil = 0, commandUs = 7000;
  uint32_t lit = 0, brightest = 0;
  unsigned commands = 0, attempts = 0;

  // 像发送线程一样运行一段时间
  void run(uint64_t us) {
    const uint64_t end = now + us;
    while (now < end) {
      uint32_t level;
      uint64_t pause;
      const auto step = state.next(now, &level, &pause);
      if (step == BacklightState::Rest) { now = end; return; }
      if (step == BacklightState::Wait) { expect(pause > 0 && pause <= BacklightState::longestPause, "等待的时间"); now += pause < end - now ? pause : end - now; continue; }
      const bool accepted = now >= busyUntil;
      attempts++;
      now += commandUs;
      if (accepted) { lit = level; commands++; if (level > brightest) brightest = level; }
      state.finished(now, level, accepted);
    }
  }
  bool resting() { uint32_t level; uint64_t pause; return state.next(now, &level, &pause) == BacklightState::Rest; }
};
constexpr uint64_t second = 1000000, tick = second / 120;

// 系统的渐变：每 1/120 秒一条请求，从 from 到 to 共 steps 步，只发第 first 到 last 步
void fade(Bench &b, uint32_t from, uint32_t to, unsigned steps, unsigned first, unsigned last) {
  for (unsigned i = first; i <= last; i++) {
    b.state.request(b.now, from + (static_cast<int>(to) - static_cast<int>(from)) * static_cast<int>(i) / static_cast<int>(steps), 0);
    b.run(tick);
  }
}
Bench lit(uint32_t level) {
  Bench b;
  b.state.panel = b.state.target = b.lit = level;
  return b;
}
}  // namespace

int main() {
  {
    Bench b;
    b.state.panel = b.state.target = b.lit = 255;
    b.run(second);
    expect(!b.attempts && b.resting(), "没有请求时不发命令");
    b.state.request(b.now, 180, 0);
    b.run(second);
    expect(b.lit == 180 && b.commands == 1 && b.resting(), "一次请求发一条命令");
    b.state.request(b.now, 180, 0);
    b.run(second);
    expect(b.commands == 1, "数值没有变就不发");
    b.state.request(b.now, 40, second / 2);
    b.run(second / 4);
    expect(b.lit < 180 && b.lit > 40, "渐变的中间值");
    b.run(second);
    expect(b.lit == 40 && b.resting() && b.commands > 10 && b.commands < 35, "渐变到终点");
  }
  // 灭屏、亮屏时面板正忙。不管失败过多少次，恢复以后都要亮起来
  for (unsigned outage = 0; outage < 100; outage += 3) {
    Bench b;
    b.state.panel = b.state.target = b.lit = 180;
    b.busyUntil = b.now + outage * second;
    b.state.power(false);
    b.run((outage + 5) * second);
    if (outage < 60) expect(b.lit == BACKLIGHT_OFF && b.state.panel == BACKLIGHT_OFF, "忙完以后背光关掉");
    expect(b.attempts < 27, "忙的时候不会一直发");
    b.state.power(true);
    b.run(second / 10);
    expect(b.lit == 180 && b.state.panel == 180 && !b.state.uncertain, "亮屏时重新尝试");
  }
  {
    // 报告里的情况：连续失败很多次、放弃以后，链路恢复，再灭屏亮屏
    Bench b;
    b.state.panel = b.lit = 100;
    b.state.target = 100;
    b.busyUntil = ~0ull;
    b.state.request(b.now, 180, 0);
    b.run(600 * second);
    expect(b.state.givenUp() && b.resting() && b.state.panel == 100, "放弃以后停下，不说谎");
    b.busyUntil = 0;
    b.state.power(false);
    b.run(second);
    expect(b.lit == BACKLIGHT_OFF, "放弃以后熄屏仍然有效");
    b.state.power(true);
    b.run(second);
    expect(b.lit == 180, "放弃以后亮屏恢复成系统要的亮度");
    // 亮着屏幕放弃，之后系统再调节亮度
    b.busyUntil = ~0ull;
    b.state.request(b.now, 200, 0);
    b.run(600 * second);
    const unsigned before = b.attempts;
    b.run(600 * second);
    expect(b.state.givenUp() && b.attempts == before, "放弃以后不再占用链路");
    b.busyUntil = 0;
    b.state.request(b.now, 210, 0);
    b.run(second);
    expect(b.lit == 210, "放弃以后新的请求会重新尝试");
  }
  {
    // 只有一半收到：回到原来的数值也要重发
    Bench b;
    b.state.panel = b.state.target = b.lit = 100;
    b.busyUntil = b.now + 1;
    b.state.request(b.now, 200, 0);
    uint32_t level;
    uint64_t pause;
    expect(b.state.next(b.now, &level, &pause) == BacklightState::Send && level == 200, "发送新的亮度");
    b.state.finished(b.now, level, false);
    b.lit = 200;
    b.state.request(b.now, 100, 0);
    b.run(second);
    expect(b.lit == 100 && b.commands == 1, "失败以后重发原来的亮度");
  }
  {
    // 熄屏之前的渐变还有几步没到，不能把屏幕点亮
    Bench b;
    b.state.panel = b.state.target = b.lit = 180;
    b.state.power(false);
    b.run(20000);
    b.brightest = 0;
    b.state.request(b.now, 60, 0);
    b.run(second);
    expect(b.lit == BACKLIGHT_OFF && !b.brightest && b.state.target == 60, "只记下数值");
    expect(b.state.power(true) && !b.state.power(true), "只有状态改变时才算");
    b.run(second);
    expect(b.lit == 60, "亮屏时用记下的数值");
    b.state.power(false);
    b.run(second);
    b.state.request(b.now, 90, second / 4);
    b.state.power(true);
    b.run(20000);
    expect(b.lit == 90, "从熄屏直接到目标，没有渐变");
    b.run(second);
    expect(b.lit == 90 && b.resting(), "之后不会再按渐变变暗");
  }
  // 复核里的情况：熄屏以后又来了请求，不管隔了多久、之前是不是已经降到最暗，屏幕上都没有画面，背光不能亮
  const uint32_t lastLevels[] = {140, BACKLIGHT_MIN};
  const uint64_t delays[] = {1000, 20000, 200000, 499999, 500000, 5 * second, 3600 * second};
  for (const uint32_t before : lastLevels)
    for (const uint64_t late : delays) {
      Bench b = lit(180);
      b.state.request(b.now, before, 0);
      b.run(tick);
      b.state.power(false);
      b.run(late);
      b.brightest = 0;
      b.state.request(b.now, 120, 0);
      b.run(second);
      expect(!b.brightest && b.lit == BACKLIGHT_OFF, "没有画面时，请求不点亮屏幕");
      expect(b.state.power(true), "画面来了就亮屏");
      b.run(second / 10);
      expect(b.lit == 120, "亮度是最后一次请求的数值");
      b.run(20 * second);
      expect(b.lit == 120 && b.resting(), "之后一直亮着");
    }
  {
    // 渐变长达一秒，熄屏以后还在继续
    Bench b = lit(300);
    fade(b, 300, 100, 120, 1, 10);
    b.state.power(false);
    b.run(20000);
    b.brightest = 0;
    fade(b, 300, 100, 120, 11, 120);
    expect(!b.brightest, "熄屏以后继续的渐变不亮屏");
  }
  {
    // v168 真机上的顺序：亮屏时先来亮度请求，逐步变化，过一阵才有画面。画面一到就是系统当时要的亮度
    Bench b = lit(255);
    b.state.power(false);
    b.run(second);
    fade(b, 171, 160, 120, 0, 60);
    expect(b.lit == BACKLIGHT_OFF && b.state.early == 61, "画面来之前不亮");
    b.state.power(true);
    b.run(20000);
    expect(b.lit == 166, "画面一到就亮起来，没有从零渐变");
    fade(b, 171, 160, 120, 61, 120);
    expect(b.lit == 160, "渐变继续");
  }
  // 复核里的情况：亮着的时候命令连续失败，正在等下一次重试，这时熄屏。不能等到退避结束才处理
  for (unsigned tries = 1; tries < 12; tries++) {
    Bench b = lit(180);
    b.busyUntil = ~0ull;
    b.state.request(b.now, 100, 0);
    while (b.state.failures < tries) b.run(1000);
    b.busyUntil = 0;
    b.state.power(false);
    b.run(10000);
    expect(b.lit == BACKLIGHT_OFF, "重试之间熄屏，立即关掉背光");
  }
  {
    // 每秒 60 次的小步请求，面板一直忙：发送次数有上限
    Bench b;
    b.state.panel = b.state.target = b.lit = 50;
    b.busyUntil = ~0ull;
    for (unsigned i = 0; i < 600; i++) { b.state.request(b.now, 51 + i % 300, 0); b.run(second / 60); }
    expect(b.attempts < 15, "请求多时也按间隔重试");
    b.busyUntil = 0;
    b.run(5 * second);
    expect(b.lit == 51 + 599 % 300, "恢复后到最后一次请求的亮度");
  }
  {
    // 发送期间来了新的请求或熄屏，发完立即处理，不等一步
    Bench b;
    b.state.panel = b.state.target = b.lit = 50;
    b.state.request(b.now, 60, 0);
    uint32_t level;
    uint64_t pause;
    expect(b.state.next(b.now, &level, &pause) == BacklightState::Send && level == 60, "第一条");
    b.state.request(b.now + 3000, 70, 0);
    b.state.finished(b.now + 7000, 60, true);
    expect(b.state.next(b.now + 7000, &level, &pause) == BacklightState::Send && level == 70, "紧接着第二条");
    b.state.power(false);
    b.state.finished(b.now + 14000, 70, true);
    expect(b.state.next(b.now + 14000, &level, &pause) == BacklightState::Send && level == BACKLIGHT_OFF, "紧接着熄屏");
  }
  printf("%u 项检查，%u 项失败\n", checks, failed);
  return failed != 0;
}
