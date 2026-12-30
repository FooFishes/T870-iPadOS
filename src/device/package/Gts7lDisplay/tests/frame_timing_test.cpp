// 编译：g++ -std=c++17 -Wall -Wextra -fsanitize=address,undefined tests/frame_timing_test.cpp
#include <cstdio>
#include <vector>
#include "../FrameTiming.h"
using namespace panel_timing;

namespace {
unsigned checks, failures;
void expect(bool ok, const char *what) { checks++; if (!ok) { failures++; printf("失败：%s\n", what); } }

constexpr uint32_t lines = 2594;
// 理想的面板：从 offset 微秒开始，每秒 mHz / 1000 帧
struct Panel {
  double hz;
  uint32_t firstFrame = 0;
  Position at(double us) const {
    const double frames = us * hz / 1e6;
    const uint32_t whole = static_cast<uint32_t>(frames);
    return {firstFrame + whole, static_cast<uint32_t>((frames - whole) * lines), static_cast<uint64_t>(us)};
  }
};

void rates() {
  for (const double hz : {59.94, 60.0, 119.88, 120.0}) {
    const uint32_t want = hz < 100 ? 60000 : 120000;
    // 睡过头多久都不影响，包括报告里的 400 毫秒
    for (const double us : {100000.0, 200000.0, 400000.0, 1000000.0, 7300000.0})
      for (uint32_t first : {0u, 0xfffffff0u}) {
        const Panel p = {hz, first};
        expect(nominal(rate(p.at(1234), p.at(1234 + us), lines)) == want, "刷新率");
      }
  }
  const Panel p = {120};
  expect(nominal(rate(p.at(0), {24, 0, 400000}, lines)) == 60000, "400 毫秒里 24 帧是 60 赫兹");
  expect(!rate(p.at(5000), p.at(5000), lines) && !rate({7, 100, 0}, {7, 100, 200000}, lines) && !rate({7, 100, 0}, {7, 50, 200000}, lines), "没有前进");
  expect(nominal(rate({0, 0, 0}, {18, 0, 200000}, lines)) == 90000, "不是 60 或 120 时用实测值");
  expect(!nominal(5000) && !nominal(400000) && !nominal(0), "不合理的刷新率");
}

void recheck() {
  // 开机时把 60 量成了 120：几秒内改正，而且只改一次
  RateWatch w = {};
  uint32_t current = 120000, changes = 0;
  for (uint32_t f = 0; f < 600; f++) if (const uint32_t r = w.refresh(f, f * 16667ull, current)) { current = r; changes++; }
  expect(current == 60000 && changes == 1, "量错以后改正");
  // 正常运行，加上抖动，不改
  for (uint32_t f = 0, base = 600; f < 12000; f++) if (w.refresh(base + f, 600 * 16667ull + f * 16667ull + f % 7 * 300, current)) changes++;
  expect(changes == 1, "正常时不改");
  // 停了 0.4 秒又继续：那一段量出来偏低，下一段恢复正常，不改
  w.restart();
  uint64_t us = 0;
  for (uint32_t f = 0; f < 1000; f++) { us += f == 200 ? 400000 : 16667; if (w.refresh(f, us, current)) changes++; }
  expect(changes == 1, "一次停顿不改刷新率");
}

// 报告里的模拟：面板在 stopLine 停住，看一秒钟看多少次。旧的办法只等这一帧剩下的行数
struct Result { unsigned loops, refreshes; };
Result watch(double us, double stopAt, double resumeAt, double wakeDelay, bool old, bool *stalled = nullptr, uint32_t frozenLine = 2593) {
  const double period = 1e6 / 120;
  Pacer pacer = {};
  Result r = {0, 0};
  auto read = [&](double t) -> Position {
    const Panel p = {120};
    if (t < stopAt) return p.at(t);
    if (t < resumeAt) { Position q = p.at(stopAt); q.line = frozenLine; return q; }
    Position q = p.at(t - (resumeAt - stopAt));
    return q;
  };
  for (double now = 0; now < us;) {
    const Position p = read(now);
    const uint64_t wait = old ? static_cast<uint64_t>(period * (lines - p.line) / lines + 30)
                              : pacer.next(static_cast<uint64_t>(now), p.frame, p.line, lines, static_cast<uint64_t>(period), 30);
    if (stalled && pacer.stalled) *stalled = true;
    now += wait + 1 + wakeDelay;
    r.loops++;
    if (read(now).frame != p.frame) r.refreshes++;
  }
  return r;
}
void pacing() {
  const double second = 1e6, never = 1e12;
  bool stalled = false;
  for (const double late : {0.0, 50.0, 500.0}) {
    const Result r = watch(10 * second, never, never, late, false, &stalled);
    expect(r.refreshes >= 1190 && r.refreshes <= 1201 && r.loops <= r.refreshes + 20 && !stalled, "正常时每次刷新看一次");
  }
  const Result before = watch(second, 0.1, never, 0, true), after = watch(second, 0.1, never, 0, false, &stalled);
  expect(before.loops > 10000, "旧的办法会一直转");
  expect(after.loops < 150 && !after.refreshes && stalled, "停在末行时放慢");
  expect(watch(11 * second, 0.1, never, 0, false).loops < 300, "停得久了更慢");
  expect(watch(second, 0.1, never, 0, false, nullptr, 0).loops < 150, "停在第一行");
  // 停 2 秒后继续：很快恢复成每次刷新都看
  const Result resumed = watch(12 * second, second, 3 * second, 0, false);
  expect(resumed.refreshes >= 9 * 120 + 110 && resumed.loops < 1500, "继续以后恢复正常");
  printf("停在末行一秒：旧 %u 次，新 %u 次\n", before.loops, after.loops);
}

void flips() {
  FlipStats s = {};
  // 稳定的 120 帧：每次刷新换一帧。帧号会绕回
  uint32_t frame = 0xffffffc0;
  for (unsigned i = 0; i < 100; i++, frame++) { s.submitted(frame); s.shown(frame + 1); }
  expect(s.measured == 100 && s.gaps[0] == 99 && !s.late && !s.unclear, "120 帧");
  s = {};
  for (unsigned i = 0; i < 100; i++, frame += 2) { s.submitted(frame); s.waiting(frame); s.shown(frame + 1); }
  expect(s.gaps[1] == 99 && !s.late, "60 帧内容正常占两次刷新");
  // 报告里的情况：额外迟到一两次刷新，每次刷新都看过，时刻是清楚的
  s = {};
  s.submitted(10); s.shown(11);
  s.submitted(11); s.waiting(12); s.shown(13);
  s.submitted(13); s.waiting(14); s.waiting(15); s.shown(16);
  expect(s.late == 2 && s.gaps[1] == 1 && s.gaps[2] == 1 && !s.gaps[0] && s.measured == 3, "迟到要算出来");
  s.shown(17);
  expect(s.measured == 3 && !s.unclear, "没有提交就没有新的画面");
  s.submitted(1000); s.shown(1001);
  s.submitted(1005); s.shown(1006);
  expect(s.gaps[5] == 1 && s.gaps[4] == 1, "静止以后重新开始");
  // 复核里的情况：很久没有看，不知道是哪一次刷新生效的；同一帧号里又生效了一次。都不能算成“隔一次刷新”
  s = {};
  s.submitted(20); s.shown(21);
  s.submitted(21); s.shown(24);
  s.submitted(24); s.shown(25);
  s.submitted(25); s.shown(25);
  s.submitted(25); s.shown(26);
  uint32_t total = 0;
  for (const uint32_t n : s.gaps) total += n;
  expect(!total && s.unclear == 2 && s.measured == 3 && !s.late, "说不清的不算间隔，也不影响前后两帧");
}
}  // namespace

int main() {
  rates();
  recheck();
  pacing();
  flips();
  printf("%u 项检查，%u 项失败\n", checks, failures);
  return failures != 0;
}
