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
  static constexpr uint64_t staleUs = 200000;       // 熄屏后这么短时间里到来的请求，是熄屏之前那段渐变剩下的

  uint32_t target;                                  // 系统要的亮度
  uint32_t panel;                                   // 最后一次发送成功的亮度，0 表示背光关着或者还不知道
  uint32_t from;                                    // 渐变的起点
  uint64_t begun, period;                           // 渐变的开始时刻和长度
  uint64_t darkSince, notBefore;
  unsigned failures;                                // 连续失败的次数
  bool dark;                                        // 已经熄屏
  bool uncertain;                                   // 上一次没有发成功。面板两半可能不一样，即使目标回到原来的数值也要重发

  enum Step { Rest, Wait, Send };

  uint32_t goal() const { return dark ? static_cast<uint32_t>(BACKLIGHT_OFF) : target; }
  bool givenUp() const { return failures >= quickTries + slowTries; }

  // 熄屏或亮屏，返回状态有没有变。不管之前失败过多少次，这时都重新开始
  bool power(uint64_t now, bool on) {
    if (dark != on) return false;
    dark = !on;
    if (dark) darkSince = now;
    failures = 0;
    notBefore = 0;
    return true;
  }

  // 系统请求的亮度和渐变长度。返回是否因此亮屏：系统要亮屏时不等第一帧画面，但剩下的旧请求不能把刚关掉的屏幕点亮
  bool request(uint64_t now, uint32_t level, uint64_t length) {
    from = panel;
    target = level;
    begun = now;
    period = length;
    if (givenUp()) { failures = quickTries; notBefore = 0; }
    return level > BACKLIGHT_MIN && dark && now - darkSince >= staleUs && power(now, true);
  }

  // 现在该做什么。Send：发送 level；Wait：过 pause 再来问；Rest：没有事，等系统的下一次请求
  Step next(uint64_t now, uint32_t *level, uint64_t *pause) const {
    const uint32_t end = goal();
    *level = panel && !dark ? backlight_fade(from, end, now - begun, period) : end;
    *pause = 0;
    const bool same = *level == panel && !uncertain;
    if ((same && *level == end) || givenUp()) return Rest;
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
