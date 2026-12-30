// SPDX-License-Identifier: MIT
// 背光的状态：系统要多亮，屏幕开着没有，面板真正收到的是多少，发送失败以后什么时候再试。
// 不接触硬件，时间（微秒）由调用者给出，测试在电脑上运行。全部字段为 0 就是初始状态
#pragma once
#include "PanelLink.h"

struct BacklightState {
  static constexpr uint64_t stepUs = 16000;         // 渐变时每一步的间隔，也是刚失败时再试的间隔
  static constexpr unsigned quickTries = 5;         // 命令通道忙通常一两帧就过去，先连着试几次
  static constexpr unsigned slowTries = 20;         // 之后越隔越久，一共约一分钟
  static constexpr uint64_t firstPause = 250000, longestPause = 4000000;
  static constexpr uint64_t quietUs = 500000;       // 渐变的请求每秒 60 到 120 次。隔了这么久再来的，是新的一段
  static constexpr uint64_t confirmUs = 3000000;    // 因亮度请求而亮屏后，画面最多可以晚到这么久

  uint32_t target;                                  // 系统要的亮度
  uint32_t panel;                                   // 最后一次发送成功的亮度，0 表示背光关着或者还不知道
  uint32_t from;                                    // 渐变的起点
  uint64_t begun, period;                           // 渐变的开始时刻和长度
  uint64_t darkSince, notBefore;
  unsigned failures;                                // 连续失败的次数
  bool dark;                                        // 已经熄屏
  bool uncertain;                                   // 上一次没有发成功。面板两半可能不一样，即使目标回到原来的数值也要重发
  uint32_t epoch, run;                              // 熄屏和亮屏的序号，每次切换加一；正在进行的这段请求从哪个序号开始
  uint64_t lastRequest, litSince;
  bool unconfirmed;                                 // 因亮度请求而亮屏，还没有等到画面
  uint32_t late;                                    // 这次熄屏以后，属于旧渐变的请求有几条，最后一条迟到多久
  uint64_t latest;

  enum Step { Rest, Wait, Send };

  uint32_t goal() const { return dark ? static_cast<uint32_t>(BACKLIGHT_OFF) : target; }
  bool givenUp() const { return failures >= quickTries + slowTries; }

  // 由画面决定的熄屏或亮屏，返回状态有没有变。不管之前失败过多少次，这时都重新开始
  bool power(uint64_t now, bool on) {
    if (on) unconfirmed = false;
    if (dark != on) return false;
    dark = !on;
    epoch++;
    unconfirmed = false;
    if (dark) { darkSince = now; late = 0; latest = 0; }
    failures = 0;
    notBefore = 0;
    return true;
  }

  // 系统请求的亮度和渐变长度。返回是否因此亮屏：系统有时先提高亮度，画面后到，这时不等画面。
  // 熄屏之前开始的那段渐变，迟到多少条都不能点亮屏幕，只记下数值。安静了一阵，或者那段渐变已经降到底，之后的才是新的意图
  bool request(uint64_t now, uint32_t level, uint64_t length) {
    if (now - (lastRequest > darkSince ? lastRequest : darkSince) >= quietUs || target <= BACKLIGHT_MIN) run = epoch;
    lastRequest = now;
    from = panel;
    target = level;
    begun = now;
    period = length;
    if (givenUp()) { failures = quickTries; notBefore = 0; }
    if (level <= BACKLIGHT_MIN || !dark) return false;
    if (run != epoch) { late++; latest = now - darkSince; return false; }
    power(now, true);
    unconfirmed = true;
    litSince = now;
    return true;
  }

  // 因请求而亮屏，画面却一直没有来：屏幕上还是熄屏时的黑色，说明那条请求不是要亮屏，重新关掉。以后有画面时照常亮起
  bool expired(uint64_t now) { return unconfirmed && now - litSince >= confirmUs && power(now, false); }

  // 现在该做什么。Send：发送 level；Wait：过 pause 再来问；Rest：没有事，等系统的下一次请求，pause 不为 0 时最多等这么久
  Step next(uint64_t now, uint32_t *level, uint64_t *pause) const {
    const uint32_t end = goal();
    *level = panel && !dark ? backlight_fade(from, end, now - begun, period) : end;
    *pause = 0;
    const bool same = *level == panel && !uncertain;
    if ((same && *level == end) || givenUp()) {
      if (unconfirmed) *pause = now - litSince < confirmUs ? confirmUs - (now - litSince) : 1;
      return Rest;
    }
    if (now < notBefore) { *pause = notBefore - now; return Wait; }
    if (same) { *pause = stepUs; return Wait; }
    return Send;
  }

  // 发送的结果
  void finished(uint64_t now, uint32_t level, bool accepted) {
    uncertain = !accepted;
    if (accepted) {
      panel = level;
      failures = 0;
      if (level == target) period = 0;              // 到了，不再按时间计算
      notBefore = dark || now - begun >= period ? 0 : now + stepUs;   // 只有渐变的中间几步要隔开；发送期间来的新请求立即处理
      return;
    }
    failures++;
    uint64_t wait = stepUs;
    if (failures >= quickTries) {
      wait = firstPause;
      for (unsigned i = quickTries; i < failures && wait < longestPause; i++) wait *= 2;
      if (wait > longestPause) wait = longestPause;
    }
    notBefore = now + wait;
  }
};
