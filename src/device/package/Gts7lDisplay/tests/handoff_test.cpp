// 编译：g++ -std=c++17 -Wall -Wextra -fsanitize=address,undefined tests/handoff_test.cpp
#include <cstdio>
#include <cstdlib>
#include "../Handoff.h"
#include "../ScreenState.h"

namespace {
unsigned checks, failures;
void expect(bool ok, const char *what) { checks++; if (!ok) { failures++; printf("失败：%s\n", what); } }

// 切换在提交之后 latchUs 微秒才生效
struct Display {
  unsigned now = 0, latchUs = 0, slept = 0;
  bool wait() {
    const unsigned began = now;
    return handoff::flipTaken([&] { return now - began < latchUs; }, [&](unsigned us) { now += us; }, [&](unsigned ms) { now += ms * 1000; slept += ms; });
  }
};

void waiting() {
  for (unsigned us = 0; us < 200000; us += 250) {
    Display d;
    d.latchUs = us;
    const bool taken = d.wait();
    if (us <= 45000) expect(taken && d.now < us + 1000, "等到生效为止");
    if (us > 60000) expect(!taken, "没有生效不能说生效了");
    expect(d.now <= 60000, "等待有上限");
    if (us <= 17000) expect(!d.slept, "正常的一帧之内不睡眠");
  }
}

// 驱动、组件和插件一起走很多帧。插件把序号写进它选的那一块；屏幕不能显示正在写的一块，也不能退回旧画面
void swaps() {
  handoff::Turn turn = {};
  uint64_t memory[2] = {}, sequence = 0, newest = 0;
  unsigned shown = 0, late = 0;
  srand(1);
  for (unsigned i = 0; i < 20000; i++) {
    sequence++;
    turn.deliver(sequence);
    memory[sequence & 1] = sequence;
    const int what = rand() % 20;
    if (what == 0) {
      // 组件等不及，由 CPU 画了一帧，插件后来才说画完
      turn.cancel();
      memory[0] = newest = ++sequence;
      shown = 0;
      late++;
      expect(!turn.finish(sequence - 1), "迟到的完成不算");
    } else {
      const unsigned block = sequence & 1;
      expect(!turn.finish(sequence + 2) && !turn.finish(0), "别的序号不算");
      if (turn.finish(sequence)) { shown = block; newest = sequence; }
      expect(!turn.finish(sequence), "同一帧只能完成一次");
    }
    expect(memory[shown] == newest, "屏幕上是最新的一帧");
  }
  expect(late > 500, "测到了迟到的情况");
}

void blanking() {
  ScreenState s = {};
  auto r = s.finished(true);
  expect(!r.changed && !r.byProcessor, "普通画面");
  s.blank();
  r = s.finished(true);
  expect(r.changed && !r.on && r.byProcessor && s.blankScreen, "空白画面熄屏");
  r = s.finished(true);
  expect(r.changed && r.on && !s.blankScreen, "下一帧亮屏");
  // 报告里的情况：空白画面没有画成功，下一帧是正常画面
  s.blank();
  r = s.finished(false);
  expect(!r.changed && !s.blankScreen, "失败时状态不变");
  s.copied();
  r = s.finished(true);
  expect(!r.changed && !s.blankScreen && r.byProcessor, "正常画面不会误熄屏");
  r = s.finished(true);
  expect(!r.byProcessor, "标志只用一次");
  // 熄屏以后一帧失败，再来一次空白画面
  s.blank();
  s.finished(true);
  expect(!s.finished(false).changed && s.blankScreen, "失败的正常画面不亮屏");
  s.blank();
  expect(!s.finished(true).changed, "重复的空白画面不重复熄屏");
}
}  // namespace

int main() {
  waiting();
  swaps();
  blanking();
  printf("%u 项检查，%u 项失败\n", checks, failures);
  return failures != 0;
}
