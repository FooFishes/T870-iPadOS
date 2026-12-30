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
constexpr uint64_t second = 1000000;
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
    b.state.power(b.now, false);
    b.run((outage + 5) * second);
    if (outage < 60) expect(b.lit == BACKLIGHT_OFF && b.state.panel == BACKLIGHT_OFF, "忙完以后背光关掉");
    expect(b.attempts < 27, "忙的时候不会一直发");
    b.state.power(b.now, true);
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
    b.state.power(b.now, false);
    b.run(second);
    expect(b.lit == BACKLIGHT_OFF, "放弃以后熄屏仍然有效");
    b.state.power(b.now, true);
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
    b.state.power(b.now, false);
    b.run(20000);
    b.brightest = 0;
    expect(!b.state.request(b.now, 60, 0), "迟到的请求不亮屏");
    b.run(second);
    expect(b.lit == BACKLIGHT_OFF && !b.brightest && b.state.target == 60, "只记下数值");
    expect(b.state.power(b.now, true) && !b.state.power(b.now, true), "只有状态改变时才算");
    b.run(second);
    expect(b.lit == 60, "亮屏时用记下的数值");
    b.state.power(b.now, false);
    b.run(second);
    expect(!b.state.request(b.now, BACKLIGHT_MIN, 0), "最暗的请求不亮屏");
    expect(b.state.request(b.now, 90, second / 4), "系统要亮屏时不等第一帧");
    b.run(20000);
    expect(b.lit == 90, "从熄屏直接到目标，没有渐变");
    b.run(second);
    expect(b.lit == 90 && b.resting(), "之后不会再按渐变变暗");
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
    b.state.power(b.now + 9000, false);
    b.state.finished(b.now + 14000, 70, true);
    expect(b.state.next(b.now + 14000, &level, &pause) == BacklightState::Send && level == BACKLIGHT_OFF, "紧接着熄屏");
  }
  printf("%u 项检查，%u 项失败\n", checks, failed);
  return failed != 0;
}
