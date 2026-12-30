// SPDX-License-Identifier: MIT
// 与 Metal 插件轮流使用两块画面内存的规则。插件按帧的序号决定写哪一块，驱动按同一个序号换过去。测试在电脑上运行
#pragma once
#include <stdint.h>

namespace handoff {

// 插件手里的那一帧。同一时刻最多一帧，序号从 1 开始
struct Turn {
  uint64_t held;                    // 0 表示没有

  void deliver(uint64_t sequence) { held = sequence; }
  // 屏幕已经改作别的用途：CPU 画了一帧，或者改成直接显示。之后迟到的完成不能再把旧画面换上去
  void cancel() { held = 0; }
  // 插件说画完了。只有正是手里的那一帧才能换过去
  bool finish(uint64_t sequence) {
    if (!held || held != sequence) return false;
    held = 0;
    return true;
  }
};

// 等上一次切换生效，返回是否已经生效。正常不超过一帧（120 赫兹时 8.3 毫秒），所以先短间隔地看；
// 过了约 20 毫秒说明不正常，改为睡眠，再过约 30 毫秒放弃。没有生效时那块内存还在屏幕上，不能交给 GPU 写
template <typename Pending, typename Spin, typename Sleep>
bool flipTaken(Pending pending, Spin spin, Sleep sleep) {
  for (unsigned i = 0; i < 40; i++) {
    if (!pending()) return true;
    spin(500);
  }
  for (unsigned i = 0; i < 30; i++) {
    if (!pending()) return true;
    sleep(1);
  }
  return !pending();
}
}  // namespace handoff
