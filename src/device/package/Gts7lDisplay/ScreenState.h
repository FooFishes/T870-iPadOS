// SPDX-License-Identifier: MIT
// 从画面判断熄屏和亮屏。系统熄屏时提交一次空白画面，亮屏时重新提交正常画面；它关闭显示电源的请求到不了驱动。测试在电脑上运行
#pragma once
#include <stdint.h>

struct ScreenState {
  bool blankFrame;                  // 正在处理的这一帧是空白画面。只对这一帧有效，不管它成功还是失败
  bool blankScreen;                 // 屏幕上现在是空白画面
  bool byProcessor;                 // 这一帧由 CPU 画到第一块内存
  uint32_t changes;                 // 一共亮灭变了几次，奇数表示现在熄着。别的线程只读它，中间又变回来的也看得出

  struct Result { bool changed, on, byProcessor; };

  void blank() { blankFrame = byProcessor = true; }
  void copied() { byProcessor = true; }
  // 一帧处理完。失败时屏幕上仍是原来的画面，状态不变
  Result finished(bool ok) {
    const bool blank = blankFrame, processor = byProcessor;
    blankFrame = byProcessor = false;
    if (!ok || blank == blankScreen) return {false, !blankScreen, processor};
    blankScreen = blank;
    __atomic_store_n(&changes, changes + 1, __ATOMIC_RELEASE);
    return {true, !blank, processor};
  }
};
