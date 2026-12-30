// SPDX-License-Identifier: MIT
// 换画面的规则：屏幕正在读哪一块，提交了哪一块，哪一块可以交给 GPU 写。
// 只处理数字，读写寄存器和加锁由 Scanout.cpp 负责，测试在电脑上运行。全部字段为 0 就是初始状态
#pragma once
#include <stdint.h>

namespace handoff {

struct Frame { uint64_t at, row; };                 // 画面的地址和一行的字节数，at 为 0 表示没有

// 硬件确认上一次切换之前不提交下一次。直接改写还没生效的提交时，不知道哪一份先上屏幕，两份都不能当作空闲
struct Screen {
  uint64_t lines;                                   // 一帧有多少行
  Frame scanning;                                   // 硬件确认过的、屏幕正在读的画面
  Frame submitted;                                  // 已经写进寄存器，还没有生效
  Frame queued;                                     // 等 submitted 生效以后再提交，只留最新的一帧
  uint32_t waited, replaced;                        // 排过队的帧数；其中被更新的画面替换、没有上过屏幕的帧数

  const Frame &newest() const { return queued.at ? queued : submitted.at ? submitted : scanning; }
  // 这一帧有没有一部分在从 at 开始的 bytes 字节里
  bool covers(const Frame &frame, uint64_t at, uint64_t bytes) const { return frame.at && frame.at < at + bytes && at < frame.at + frame.row * lines; }
  // 这段内存里有没有屏幕正在读，或者随时会开始读的
  bool used(uint64_t at, uint64_t bytes) const { return covers(scanning, at, bytes) || covers(submitted, at, bytes) || covers(queued, at, bytes); }

  // 要求显示一帧。返回 true 时由调用者写寄存器，false 表示排队
  bool show(Frame frame) {
    if (submitted.at) {
      waited++;
      if (queued.at) replaced++;
      queued = frame;
      return false;
    }
    submitted = frame;
    return true;
  }
  // 硬件确认 submitted 已经生效。返回接着要写进寄存器的一帧，没有时 at 为 0
  Frame latched() {
    scanning = submitted;
    submitted = queued;
    queued = {};
    return submitted;
  }

  // 相邻的两块里哪一块可以交给 GPU 写，-1 表示都可能在屏幕上。都空着时用第二块，第一块留给 CPU
  int spare(uint64_t first, uint64_t second) const { return !used(second, second - first) ? 1 : !used(first, second - first) ? 0 : -1; }
};

// 显示一帧时每行的字节数：装得下引导程序那样的一整行，是整数个像素，而且写得进 16 位的寄存器
inline bool usableRow(uint64_t row, uint64_t least) { return row >= least && row <= 0xffff && !(row & 3); }

// 直接显示用的四个窗口，数量和大小由显示组件规定。从开始改映射，到硬件确认同步，中间的窗口不能显示，也不能再给别人改：
// 里面可能一半是新画面一半是旧画面，也可能指着已经还给系统的内存。
// UniXNU 的 NativeLegacyDisplay.cpp 现在只提交窗口的起点（flip 的参数是 directSlots[].iova），而且换画面、改映射和释放都在它的
// 工作线程上依次进行（kickOnce，停止时经过 runAction）。这里仍然按整块内存判断，并且登记正在改的窗口，不依赖这两点
struct Windows {
  static constexpr uint32_t first = 0x40000000, bytes = 32u << 20, count = 4;
  uint32_t mapped[count];                           // 每个窗口从头起有多少字节是现在这一帧的，0 表示不能显示。后面可能还留着上一帧的映射
  uint32_t changing;                                // 每个窗口一位：正在改映射，或者正在等屏幕离开

  static constexpr uint32_t address(unsigned slot) { return first + slot * bytes; }
  void change(unsigned slot) { changing |= 1u << slot; mapped[slot] = 0; }
  void finish(unsigned slot, uint32_t size) { changing &= ~(1u << slot); mapped[slot] = size; }
  // 从 at 开始的 size 字节能不能显示，要整个在一个窗口已经映射的部分里。窗口以外是引导程序留下的内存，一直可以
  bool usable(uint64_t at, uint64_t size) const {
    if (at + size <= first || at >= address(count)) return true;
    const uint64_t slot = (at - first) / bytes;
    return at >= first && at + size <= first + slot * bytes + mapped[slot];
  }
};

// 插件手里的那一帧，同一时刻最多一帧。插件按序号的奇偶决定写哪一块（奇数是第二块），组件的序号却每次交付都加一，
// 失败和收回的也算，所以奇偶和空闲的那一块对不上。这里把块号放进交给插件的序号，插件交回来时再拆开
struct Turn {
  uint64_t held;                                    // 交给插件的序号，也就记下了 GPU 在写哪一块。0 表示没有，组件的序号从 1 开始
  bool finishing;                                   // 插件说画完了，组件还没有收下

  static uint64_t encode(uint64_t sequence, unsigned which) { return sequence << 1 | which; }
  static uint64_t sequence(uint64_t ticket) { return ticket >> 1; }

  uint64_t deliver(uint64_t sequence, unsigned which) { finishing = false; return held = encode(sequence, which); }
  // 屏幕已经改作别的用途：CPU 画了一帧，或者改成直接显示。之后迟到的完成不能再把旧画面换上去
  void cancel() { held = 0; finishing = false; }
  // 插件说画完了。返回 false 表示不是手里的那一帧
  bool finish(uint64_t ticket) {
    if (!held || held != ticket) return false;
    return finishing = true;
  }
  // 组件收下了结果。返回应当换到第几块，-1 表示不换
  int accepted(bool ok) {
    const int which = held && finishing && ok ? static_cast<int>(held & 1) : -1;
    cancel();
    return which;
  }
  // 组件没有收下这一帧，那就不能显示它。返回是不是这种情况
  bool refused(uint64_t ticket) {
    if (!finishing || held != ticket) return false;
    cancel();
    return true;
  }
};

// 等上一次切换生效时，过多久再看一次。切换只在刷新时生效，所以睡到那时再看，不占用处理器。
// 时间单位是微秒。系统为了省电会把定时器推迟最多八分之一，所以先睡到差一点，再睡剩下的
struct Wait {
  static constexpr uint64_t limitUs = 50000;        // 正常不超过一次刷新（120 赫兹时 8.3 毫秒），这么久没有生效就放弃
  static constexpr uint64_t slackUs = 30, stepUs = 100, longUs = 800;
  uint32_t frame;
  unsigned looks, quick;                            // 看过几次；刷新刚过去，接连再看几次

  // elapsed 是等了多久，seen 是面板的帧号，left 是离下一次刷新还有多久。返回 0 表示放弃
  uint64_t next(uint64_t elapsed, uint32_t seen, uint64_t left) {
    if (elapsed >= limitUs) return 0;
    if (looks++ && seen != frame) quick = 5;
    frame = seen;
    if (quick) { quick--; return stepUs; }
    if (left > longUs) return left - left / 8;
    return left + slackUs > stepUs ? left + slackUs : stepUs;
  }
};
}  // namespace handoff
