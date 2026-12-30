// 编译：g++ -std=c++17 -Wall -Wextra -fsanitize=address,undefined tests/handoff_test.cpp
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include "../Handoff.h"
#include "../ScreenState.h"

namespace {
unsigned checks, failures;
void expect(bool ok, const char *what) { checks++; if (!ok) { failures++; printf("失败：%s\n", what); } }

constexpr uint64_t period = 8333, first = 0x9c000000, second = 0x9cfa0000;

// 旧的办法：每 0.5 毫秒看一次，中间空转，最多 20 毫秒；再每毫秒睡一次，最多 30 毫秒
struct Cost { uint64_t waited, spun; unsigned looks; bool taken; };
Cost spinning(uint64_t begin, uint64_t latch) {
  Cost c = {};
  for (; c.looks < 70 && begin + c.waited < latch; c.looks++) {
    const uint64_t step = c.looks < 40 ? 500 : 1000;
    if (c.looks < 40) c.spun += step;
    c.waited += step;
  }
  c.taken = begin + c.waited >= latch;
  return c;
}
// 新的办法。系统把定时器推迟 late 分之一（最多 1 毫秒），叫醒线程再用 20 微秒
Cost sleeping(uint64_t begin, uint64_t latch, unsigned late) {
  Cost c = {};
  handoff::Wait wait = {};
  while (begin + c.waited < latch) {
    const uint64_t now = begin + c.waited, pause = wait.next(c.waited, static_cast<uint32_t>(now / period), period - now % period);
    if (!pause) break;
    const uint64_t extra = late ? pause / late : 0;
    c.waited += pause + (extra < 1000 ? extra : 1000) + 20;
  }
  c.looks = wait.looks;
  c.taken = begin + c.waited >= latch;
  return c;
}

void waiting() {
  // 切换在下一次刷新生效，寄存器过几十微秒才看得到
  for (const unsigned late : {0u, 8u}) {
    uint64_t oldDelay = 0, newDelay = 0, spun = 0;
    unsigned looks = 0, n = 0;
    for (uint64_t begin = period; begin < 2 * period; begin += 7, n++) {
      const uint64_t latch = 2 * period + begin % 3 * 40;
      const Cost before = spinning(begin, latch), after = sleeping(begin, latch, late);
      expect(before.taken && after.taken, "等到生效为止");
      expect(begin + after.waited < latch + 500, "生效以后很快就知道");
      expect(after.looks <= 12, "一次刷新里看不了几次");
      oldDelay += begin + before.waited - latch;
      newDelay += begin + after.waited - latch;
      spun += before.spun;
      looks += after.looks;
    }
    expect(newDelay <= oldDelay, "平均不比原来晚");
    printf("等待一次切换：生效以后平均晚 %llu 微秒知道，原来 %llu；看 %.1f 次，原来空转 %llu 微秒\n", static_cast<unsigned long long>(newDelay / n),
           static_cast<unsigned long long>(oldDelay / n), static_cast<double>(looks) / n, static_cast<unsigned long long>(spun / n));
  }
  // 迟到几次刷新也等得到；一直不生效时放弃，不能说生效了
  for (uint64_t latch = period; latch < 200000; latch += 997) {
    const Cost c = sleeping(period / 3, latch, 8);
    if (latch < 45000) expect(c.taken, "迟到几次刷新也等得到");
    if (latch > 70000) expect(!c.taken, "没有生效不能说生效了");
    expect(c.waited <= 60000 && c.looks < 400, "等待有上限");
  }
  // 面板停在末行：离刷新总是只差一点，不能一直看
  handoff::Wait stuck = {};
  uint64_t elapsed = 0;
  while (const uint64_t pause = stuck.next(elapsed, 7, 3)) elapsed += pause;
  expect(elapsed >= handoff::Wait::limitUs && elapsed < 60000 && stuck.looks <= 501, "面板停住时也有上限");
}

// 从 at 开始的一帧
bool used(const handoff::Screen &s, uint64_t at) { return s.used(at, second - first); }

// 一次只有一个没有确认的切换，后来的只留最新的
void flips() {
  handoff::Screen s = {};
  s.scanning = {first, 6400};
  s.lines = 2560;
  expect(s.spare(first, second) == 1 && s.newest().at == first, "开始时第一块在屏幕上");
  expect(s.show({second, 6400}) && used(s, first) && used(s, second) && s.spare(first, second) < 0, "生效之前两块都在用");
  expect(!s.show({0x40000000, 6400}) && !s.show({0x42000000, 6400}) && s.waited == 2 && s.replaced == 1, "没有生效就排队，只留最新的");
  expect(used(s, first) && used(s, second) && used(s, 0x42000000) && !used(s, 0x40000000) && s.newest().at == 0x42000000, "可能在屏幕上的都记着");
  handoff::Frame next = s.latched();
  expect(next.at == 0x42000000 && next.row == 6400 && s.scanning.at == second && !used(s, first) && s.spare(first, second) == 0, "生效以后接着提交排队的");
  next = s.latched();
  expect(!next.at && s.scanning.at == 0x42000000 && !used(s, second) && s.spare(first, second) == 1, "都不在屏幕上时用第二块");
  expect(!used(s, 0), "0 不是画面");
  // 只要有一部分重叠就算在用
  s.show({0x42000000 + 4096, 6400});
  s.latched();
  expect(s.used(0x42000000, 32u << 20) && used(s, 0x42000000) && !s.used(0x40000000, 32u << 20) && !s.used(0x44000000, 32u << 20), "窗口里靠后的地址");
  s.show({0x43f00000, 6400});
  s.latched();
  expect(s.used(0x42000000, 32u << 20) && s.used(0x44000000, 32u << 20), "跨过两个窗口");
}

void windows() {
  handoff::Windows w = {};
  constexpr uint64_t size = 6400 * 2560;
  expect(handoff::usableRow(6400, 6400) && handoff::usableRow(6656, 6400), "每行可以更长");
  for (uint32_t row : {0u, 1u, 6396u, 6399u, 6401u, 0x10000u}) expect(!handoff::usableRow(row, 6400), "每行太短、不是整数个像素或者太长");
  expect(!w.usable(0x40000000, size) && w.usable(first, size) && w.usable(0x48000000, size) && w.usable(0x40000000 - size, size), "窗口要先准备好，其他内存不管");
  w.change(1);
  expect(w.changing == 2 && !w.usable(0x42000000, size), "正在改");
  w.finish(1, 32u << 20);
  expect(!w.changing && w.usable(0x42000000, size) && w.usable(0x42000000 + 4096, size), "改好以后可以显示");
  expect(!w.usable(0x42000000 + (20u << 20), size) && !w.usable(0x42000000 - 4096, size) && !w.usable(0x40000000 - 4096, size), "要整个在一个窗口里");
  w.change(1);
  w.finish(1, 0);
  expect(!w.changing && !w.usable(0x42000000, 4096), "没有改好就不能显示");
  w.finish(1, size);
  expect(w.usable(0x42000000, size) && !w.usable(0x42000000 + 4096, size) && !w.usable(0x42000000, size + 1), "只能用映射好的部分");
}

// 驱动、组件和插件一起走很多帧。组件的序号有时跳过一个；插件把序号写进它选的那一块；屏幕不能显示正在写的一块，也不能退回旧画面
void swaps() {
  handoff::Turn turn = {};
  handoff::Screen s = {};
  s.scanning = {first, 6400};
  s.lines = 2560;
  uint64_t memory[2] = {}, sequence = 0, newest = 0;
  unsigned late = 0, turnedDown = 0;
  auto index = [](uint64_t at) { return at == second; };
  srand(1);
  for (unsigned i = 0; i < 20000; i++) {
    while (s.submitted.at) s.latched();
    sequence += 1 + rand() % 3;
    const int which = s.spare(first, second);
    const uint64_t ticket = turn.deliver(sequence, static_cast<unsigned>(which));
    const unsigned chosen = ticket & 1;            // 插件的选法
    expect(which >= 0 && static_cast<int>(chosen) == which && !used(s, chosen ? second : first), "插件写的正是空闲的那块");
    expect(handoff::Turn::sequence(ticket) == sequence, "交还组件时序号不变");
    memory[chosen] = sequence;
    const int what = rand() % 20;
    if (what == 0) {
      // 组件等不及，由 CPU 画了一帧，插件后来才说画完
      turn.cancel();
      memory[0] = newest = ++sequence;
      if (s.newest().at != first) s.show({first, 6400});
      late++;
      expect(!turn.finish(ticket) && turn.accepted(true) < 0 && !turn.refused(ticket), "迟到的完成不算");
    } else if (what == 1) {
      // 组件没有收下
      expect(turn.finish(ticket) && turn.refused(ticket) && turn.accepted(true) < 0, "没有收下就不换画面");
      turnedDown++;
    } else {
      expect(!turn.finish(ticket + 2) && !turn.finish(ticket ^ 1) && !turn.finish(0) && !turn.finishing, "别的序号不算");
      expect(turn.finish(ticket), "正是这一帧");
      if (what == 2) { expect(turn.accepted(false) < 0, "复制失败不换画面"); continue; }
      expect(turn.accepted(true) == which && turn.accepted(true) < 0 && !turn.refused(ticket), "收下以后换一次");
      s.show({which ? second : first, 6400});
      newest = sequence;
    }
    expect(memory[index(s.newest().at)] == newest, "屏幕上是最新的一帧");
  }
  expect(late > 500 && turnedDown > 500, "测到了迟到和拒收的情况");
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
  flips();
  windows();
  swaps();
  blanking();
  printf("%u 项检查，%u 项失败\n", checks, failures);
  return failures != 0;
}
