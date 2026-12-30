// SPDX-License-Identifier: MIT
// 面板刷新的计算：刷新率是多少，下一次什么时候去看，画面真正显示出来隔了几次刷新。
// 只处理数字，读寄存器和等待由 Scanout.cpp 负责，测试在电脑上运行。面板的帧计数是 32 位，会绕回
#pragma once
#include <stdint.h>

namespace panel_timing {

// ---- 刷新率 ----

// 某一时刻面板扫描到哪里。行计数从每帧开头算起，line 不超过 lines
struct Position { uint32_t frame, line; uint64_t us; };

// 两次读数之间的刷新率，单位是千分之一赫兹。用实际经过的时间除，睡过头不影响结果。没有前进时返回 0
inline uint32_t rate(const Position &from, const Position &to, uint32_t lines) {
  const uint64_t us = to.us - from.us;
  const int64_t moved = static_cast<int64_t>(static_cast<uint64_t>(to.frame - from.frame) * lines) + to.line - from.line;
  if (!us || !lines || moved <= 0) return 0;
  const uint64_t value = static_cast<uint64_t>(moved) * 1000000 / lines * 1000 / us;
  return value > UINT32_MAX ? 0 : static_cast<uint32_t>(value);
}

constexpr bool close(uint32_t a, uint32_t b, uint32_t percent) { return static_cast<uint64_t>(a > b ? a - b : b - a) * 100 <= static_cast<uint64_t>(b) * percent; }

// 面板有 60 和 120 赫兹两档。实测值接近其中一档就按那一档算，不接近但合理就用实测值，否则返回 0
inline uint32_t nominal(uint32_t measured) {
  if (close(measured, 60000, 4)) return 60000;
  if (close(measured, 120000, 4)) return 120000;
  return measured >= 40000 && measured <= 130000 ? measured : 0;
}

// 运行中核对刷新率。面板停过、换过档或者开机时量错了，都在这里改正。每次刷新时调用
struct RateWatch {
  uint32_t frame;
  uint64_t us;
  uint32_t suspect;                 // 上一段量出的不同的刷新率，连续两段一致才采用
  bool started;

  void restart() { started = false; suspect = 0; }
  // 返回应当改用的刷新率，0 表示不用改
  uint32_t refresh(uint32_t now, uint64_t at, uint32_t current) {
    if (!started) { started = true; frame = now; us = at; return 0; }
    if (at - us < 1000000) return 0;
    const uint32_t seen = nominal(rate({frame, 0, us}, {now, 0, at}, 1));
    frame = now;
    us = at;
    if (!seen || close(seen, current, 4)) { suspect = 0; return 0; }
    const bool sure = suspect && close(seen, suspect, 2);
    suspect = seen;
    return sure ? seen : 0;
  }
};

// ---- 什么时候去看 ----

// 每次等到这一帧扫完再看。醒早了就再等一小会儿；一直没有新的一帧时越看越少，不能把处理器占满。时间单位任意
struct Pacer {
  uint32_t frame;
  unsigned looks;                   // 同一帧看过几次
  uint64_t since;                   // 第一次看到这一帧的时刻
  bool stalled;

  enum : unsigned { quickLooks = 3, stallPeriods = 3, idlePeriods = 100, idleStep = 10 };

  // 返回再过多久去看
  uint64_t next(uint64_t now, uint32_t seen, uint32_t line, uint32_t lines, uint64_t period, uint64_t slack) {
    if (!looks || seen != frame) { frame = seen; looks = 0; since = now; stalled = false; }
    looks++;
    const uint64_t left = period * (lines - line) / lines + slack;
    if (looks <= quickLooks) return left;
    if (now - since >= idlePeriods * period) { stalled = true; return idleStep * period; }
    if (now - since >= stallPeriods * period) { stalled = true; return period; }
    const unsigned doubled = looks - quickLooks - 1;
    const uint64_t least = period / 16 << (doubled < 4 ? doubled : 4);
    return left > least ? left : least;
  }
};

// ---- 显示出来的节奏 ----

// 提交换画面不等于已经显示。以显示控制器确认换过去的那次刷新为准，统计相邻两次换画面隔了几次刷新，以及提交后多久才生效
struct FlipStats {
  static constexpr unsigned buckets = 6;                          // 隔 1、2、3、4 次，5 到 12 次，更久（停顿或静止）
  uint32_t gaps[buckets], flips, late;                            // late：过了不止一次刷新才生效
  uint32_t submittedAt, shownAt;
  bool open, any;

  void submitted(uint32_t frame) { submittedAt = frame; open = true; }
  // 已经生效。frame 是生效后第一次看到的帧号
  void shown(uint32_t frame) {
    if (!open) return;
    open = false;
    flips++;
    if (frame - submittedAt > 1) late++;
    if (any) {
      const uint32_t gap = frame - shownAt;
      gaps[!gap ? 0 : gap <= 4 ? gap - 1 : gap <= 12 ? 4 : 5]++;
    }
    any = true;
    shownAt = frame;
  }
};
}  // namespace panel_timing
