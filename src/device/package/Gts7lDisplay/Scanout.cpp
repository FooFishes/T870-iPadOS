// SPDX-License-Identifier: MIT
// 换画面，以及屏幕真实的刷新时刻。
//
// 引导程序让显示控制器（DPU）一直读同一块内存。换画面时只改显示管道的取数地址并提交，DPU 在两次刷新之间换过去，其余设置保持
// 引导程序的样子；寄存器和预期有任何不同就不启用。有两种用法：
//   直接显示  DPU 直接读系统画好的画面，不用复制。内存页是分散的，由 DisplayMemory.cpp 映射成连续的
//   两块轮流  GPU 把画面复制到引导程序留下的内存，那里放得下两帧，写完后面那块再换过去。直接显示不能用时走这条路
//
// 换画面和交给系统的刷新时刻要对齐：系统收到刷新通知后开始画下一帧，这时上一次切换已经生效，前一块可以写了。
// 时刻由面板接口的行计数推算，没有用 DPU 的中断。哪一块正在扫描、哪一块可以写，规则在 Handoff.h。
//
// 启动参数
//   gts7l-flip=1   只记录 DPU 的状态
//   gts7l-flip=2   两块轮流
//   gts7l-flip=3   直接显示
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "../Common/Registers.h"
#include "FrameTiming.h"
#include "Handoff.h"
#include "NativeDpuBackend.h"
#include "NativeGOPWire.h"

#define LOG(format, ...) IOLog("Gts7lScanout: " format "\n", ##__VA_ARGS__)

extern "C" {
// NativeGOPPresenter.cpp 里的同名函数，编译时改了名，由这里包一层
IOReturn component_gop_handoff_call(uint32_t method, task_t task, const void *in, size_t inSize, void *out, size_t outSize);
IOMemoryDescriptor *component_gop_handoff_memory(void);
IOReturn native_gop_handoff_call(uint32_t method, task_t task, const void *in, size_t inSize, void *out, size_t outSize);
IOMemoryDescriptor *native_gop_handoff_memory(void);
// 显示组件里的函数，用来接收 GPU 复制的结果。编译时让 NativeGOPPresenter.cpp 改为调用下面那个，再由它转交
void native_legacy_gpu_complete(void *display, int status);
void gts7l_gpu_copy_complete(void *display, int status);
// 显示组件（NativeLegacyDisplay.cpp）查询硬件刷新时刻的接口，名字是它定的
int sheng_dpu_vblank_register(void (*callback)(void *), void *context);
void sheng_dpu_vblank_arm(bool enable);
uint64_t sheng_dpu_vblank_last_abs(void);
void gts7l_color_start(volatile uint32_t *controller, uint32_t path);   // ColorMatch.cpp
void gts7l_display_frame_shown(void);                                   // Gts7lDisplay.cpp
bool gts7l_display_memory_start(uint64_t base, uint64_t end);           // DisplayMemory.cpp
void gts7l_display_memory_report(void);
void native_legacy_direct_snapshot(void);                               // 显示组件：把正在直接显示的画面复制到第一块
extern volatile uint32_t native_legacy_direct[14];                      // 它的统计，含义见 NativeLegacyDisplay.cpp
void gts7l_scanout_start(uint64_t base, uint64_t rowBytes, uint64_t rows);
void gts7l_scanout_show_first(void);
void gts7l_scanout_report(void);
uint64_t gts7l_scanout_offset(void);
bool gts7l_scanout_claim(unsigned slot);
bool gts7l_scanout_vacate(unsigned slot);
void gts7l_scanout_finish(unsigned slot, uint32_t bytes);
}

namespace {
constexpr uint64_t controller = 0xae01000;         // DPU 6.0，以下偏移都从这里算
constexpr uint32_t controllerBytes = 0x8f000;
constexpr uint64_t displayMemoryEnd = 0x9e300000;  // cont_splash 保留区的末尾

constexpr struct { uint32_t base, flush; const char *name; } pipes[] = {
  {0x04000, 1u << 0, "VIG0"},  {0x06000, 1u << 1, "VIG1"},  {0x08000, 1u << 2, "VIG2"},  {0x0a000, 1u << 18, "VIG3"},
  {0x24000, 1u << 11, "DMA0"}, {0x26000, 1u << 12, "DMA1"}, {0x28000, 1u << 24, "DMA2"}, {0x2a000, 1u << 25, "DMA3"},
};
constexpr uint32_t pipeCount = sizeof(pipes) / sizeof(pipes[0]);
enum : uint32_t { kPipeSize = 0x00, kPipeOffset = 0x08, kPipeOutput = 0x0c, kPipePosition = 0x10, kPipeAddress = 0x14, kPipeStride = 0x24, kPipeFormat = 0x30 };
constexpr uint32_t pathBase = 0x1000, pathStep = 0x200, pathCount = 6;   // CTL
enum : uint32_t { kPathTop = 0x14, kPathFlush = 0x18, kPathInterfaces = 0xf4, kPathPipes = 0xfc };
constexpr uint32_t panel = 0x6a800;                                      // INTF_1
enum : uint32_t { kPanelLine = 0x08, kPanelFrame = 0x0c, kPanelFrames = 0xac, kPanelLines = 0xb0 };

// 中断状态，没有使能中断时也会记录。刷新位应当每帧都出现，断流表示 DPU 没有及时取到画面，屏幕上会花或黑
constexpr uint32_t statusRegister = 0x14, clearRegister = 0x18, kUnderrun = 1u << 26, kRefresh = 1u << 27;

Registers dpu;
bool active, direct;                // 可以换画面；直接显示
uint64_t firstFrame, frameBytes, firstRow;
uint32_t addresses[pipeCount];      // 显示第一块时各管道的取数地址，0 表示没有用这个管道
uint32_t path, flushBits;
IOLock *lock;                       // 保护 screen、turn、windows 和 rhythm，换画面也在它里面。只做短的事情
handoff::Screen screen;
handoff::Turn turn;
handoff::Windows windows;
IODeviceMemory *both;               // 两帧，交给插件
panel_timing::FlipStats rhythm;
volatile uint64_t flips, waits, waitTicks, longestWait, waitLooks, stuck, tooLate, missed, outdated, refused, unusable;
volatile uint32_t stops;

// 面板的刷新，由 watchPanel 看着
volatile bool wanted, urgent;       // 系统要刷新通知；有一帧在排队，或者有线程在等上一次切换生效
uint64_t framePeriod;               // mach 时间
uint32_t frameRate;                 // 同一件事，千分之一赫兹
uint32_t totalLines;

uint64_t microseconds(uint64_t ticks) {
  uint64_t ns;
  absolutetime_to_nanoseconds(ticks, &ns);
  return ns / 1000;
}

void logState() {
  for (const auto &p : pipes) {
    if (!dpu.read(p.base + kPipeSize)) continue;
    LOG("%s: source %08x at %08x, output %08x at %08x, address %08x stride %x format %08x", p.name, dpu.read(p.base + kPipeSize),
        dpu.read(p.base + kPipeOffset), dpu.read(p.base + kPipeOutput), dpu.read(p.base + kPipePosition), dpu.read(p.base + kPipeAddress),
        dpu.read(p.base + kPipeStride), dpu.read(p.base + kPipeFormat));
  }
  for (uint32_t i = 0; i < pathCount; i++) {
    const uint32_t at = pathBase + i * pathStep;
    LOG("path %u: mixers %08x %08x %08x %08x, top %08x, flush %08x, interfaces %08x, pipes %08x", i, dpu.read(at), dpu.read(at + 4), dpu.read(at + 8),
        dpu.read(at + 12), dpu.read(at + kPathTop), dpu.read(at + kPathFlush), dpu.read(at + kPathInterfaces), dpu.read(at + kPathPipes));
  }
  LOG("panel: enabled %x, line %08x, frame %u, at line %u", dpu.read(panel), dpu.read(panel + kPanelLine), dpu.read(panel + kPanelFrame),
      dpu.read(panel + kPanelLines));
}

// 找出正在显示这块内存的管道和它们所在的通路
bool findPath() {
  uint32_t paths = 0;
  for (uint32_t i = 0; i < pathCount; i++) {
    const uint32_t at = pathBase + i * pathStep;
    if (dpu.read(at) | dpu.read(at + 4) | dpu.read(at + 8) | dpu.read(at + 12)) { path = at; paths++; }
  }
  for (uint32_t i = 0; i < pipeCount; i++) {
    const uint32_t address = dpu.read(pipes[i].base + kPipeAddress);
    if (!dpu.read(pipes[i].base + kPipeSize) || address < firstFrame || address >= firstFrame + frameBytes) continue;
    addresses[i] = address;
    flushBits |= pipes[i].flush;
  }
  if (paths != 1 || !flushBits) { LOG("not used: %u paths, pipes %x", paths, flushBits); return false; }
  if (firstFrame + 2 * frameBytes > displayMemoryEnd) { LOG("not used: no room for a second frame"); return false; }
  return true;
}

bool pending() { return dpu.read(path + kPathFlush) & flushBits; }

// 写寄存器，从下一次刷新起生效。以下几个函数都要持有 lock
void submit(handoff::Frame frame) {
  rhythm.submitted(dpu.read(panel + kPanelFrames));
  for (uint32_t i = 0; i < pipeCount; i++) {
    if (!addresses[i]) continue;
    dpu.write(pipes[i].base + kPipeAddress, static_cast<uint32_t>(frame.at + (addresses[i] - firstFrame)));
    dpu.write(pipes[i].base + kPipeStride, static_cast<uint32_t>(frame.row));
  }
  dpu.write(path + kPathFlush, flushBits);
}

// 看上一次切换生效没有。生效了就更新记录，提交排队的一帧，并叫醒等空闲内存的线程
void settle() {
  if (!screen.submitted.at) return;
  if (const uint32_t frame = dpu.read(panel + kPanelFrames); pending()) { rhythm.waiting(frame); return; }
  rhythm.shown(dpu.read(panel + kPanelFrames));
  if (const handoff::Frame next = screen.latched(); next.at) submit(next);
  urgent = false;
  IOLockWakeup(lock, &screen, false);
}

void watchClosely() {
  urgent = true;
  thread_wakeup(const_cast<bool *>(&wanted));
}

void show(uint64_t frame, uint64_t row) {
  settle();
  __atomic_fetch_add(&flips, 1, __ATOMIC_RELAXED);
  if (screen.show({frame, row})) submit({frame, row}); else watchClosely();
}

void showCopy(uint32_t which) {
  if (const uint64_t frame = firstFrame + which * frameBytes; frame != screen.newest().at) show(frame, firstRow);
}

uint64_t untilRefresh() { return framePeriod * (totalLines - min(dpu.read(panel + kPanelLines), totalLines)) / totalLines; }

// 等到 done 返回真，它只看 screen。要持有 lock，睡眠时会放开。返回 false 表示切换一直没有生效。
// 通常由 watchPanel 在刷新时叫醒；它来晚了，就按自己估计的时刻醒来
template <typename Done>
bool waitFor(Done done) {
  settle();
  if (done()) return true;
  const uint64_t began = mach_absolute_time();
  handoff::Wait wait = {};
  bool ok = false;
  while (!ok) {
    if (!urgent) watchClosely();
    const uint64_t pause = wait.next(microseconds(mach_absolute_time() - began), dpu.read(panel + kPanelFrames), microseconds(untilRefresh()));
    if (!pause) break;
    uint64_t deadline;
    clock_interval_to_deadline(static_cast<uint32_t>(pause), kMicrosecondScale, &deadline);
    IOLockSleepDeadline(lock, &screen, deadline, THREAD_UNINT);
    settle();
    ok = done();
  }
  const uint64_t took = mach_absolute_time() - began;
  __atomic_fetch_add(&waits, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add(&waitTicks, took, __ATOMIC_RELAXED);
  __atomic_fetch_add(&waitLooks, wait.looks, __ATOMIC_RELAXED);
  if (took > longestWait) longestWait = took;
  if (!ok) {
    __atomic_fetch_add(&stuck, 1, __ATOMIC_RELAXED);
    urgent = screen.queued.at != 0;
  }
  return ok;
}

// 等到两块内存里有一块不在屏幕上，交给 GPU 写第 sequence 帧。返回交给插件的序号，0 表示一直没有生效，两块都不能写。
// 选好以后不放开锁就记下来，中间不会有别的画面换到这一块
uint64_t lendBlock(uint64_t sequence) {
  int which = -1;
  IOLockLock(lock);
  const bool free = waitFor([&which] { return (which = screen.spare(firstFrame, firstFrame + frameBytes)) >= 0; });
  const uint64_t ticket = free ? turn.deliver(sequence, static_cast<unsigned>(which)) : 0;
  IOLockUnlock(lock);
  return ticket;
}

// ---- 直接显示 ----

bool backendStart(void *, uint32_t width, uint32_t height, uint32_t) {
  LOG("the display fetches the system's frames, %ux%u", width, height);
  return true;
}

// 组件只交来铺满屏幕的一层 BGRA。回到引导程序的内存时也走这里。
// 系统的画面带透明度，不用处理：引导程序把混合器设成了固定的不透明（读到的混合方式是 0x400，透明度 0x00ff0000）
bool backendPresent(void *, const native_dpu::LayerDesc *layer, uint32_t count, bool, uint64_t *) {
  bool usable = count == 1 && layer && layer->active && layer->format == native_dpu::kFmtBgra8 && !layer->ubwc.active && handoff::usableRow(layer->stride, firstRow);
  // 不能用的画面：返回 false 组件会按别的芯片的位置写寄存器，所以只能说接受了。组件以为原来的画面不再显示，随后会把那块内存还给系统，
  // 因此不能停在原来的画面上，要换到引导程序留下的内存，它一直有效
  IOLockLock(lock);
  turn.cancel();
  usable = usable && windows.usable(layer->iova, layer->stride * screen.lines);
  show(usable ? layer->iova : firstFrame, usable ? layer->stride : firstRow);
  IOLockUnlock(lock);
  if (!usable) {
    const uint64_t times = __atomic_add_fetch(&unusable, 1, __ATOMIC_RELAXED);
    if (!(times & (times - 1)))
      LOG("unexpected layer: %u, format %08x stride %u at %08x (%llu times)", count, count && layer ? layer->format : 0, count && layer ? layer->stride : 0,
          count && layer ? layer->iova : 0, times);
    return true;
  }
  if (layer->iova != firstFrame) gts7l_display_frame_shown();
  return true;
}

// 组件最后交来的画面是不是已经在屏幕上。排队的也要等
bool backendLatched(void *, uint64_t *) {
  IOLockLock(lock);
  settle();
  const bool latched = !screen.submitted.at;
  IOLockUnlock(lock);
  return latched;
}

NativeDpuBackendOps backend;

bool startDirect() {
  for (uint32_t i = 0; i < pipeCount; i++) if (addresses[i] && addresses[i] != firstFrame) return false;
  if (!gts7l_display_memory_start(firstFrame, displayMemoryEnd)) return false;
  backend.abiVersion = native_dpu::kBackendAbiVersion;
  backend.structSize = sizeof(backend);
  backend.name = "SM8250";
  backend.start = backendStart;
  backend.present = backendPresent;
  backend.pollLatched = backendLatched;
  const int status = native_dpu_register_backend(&backend);
  if (status) LOG("backend refused: %d", status);
  return !status;
}

// ---- 刷新时刻 ----

void (*volatile refreshed)(void *);
void *volatile refreshedContext;
volatile uint64_t lastRefresh;

void setRate(uint32_t rate) {
  uint64_t period;
  nanoseconds_to_absolutetime(NSEC_PER_SEC * 1000 / rate, &period);
  frameRate = rate;
  framePeriod = period;
}

panel_timing::Position position() {
  for (;;) {
    const uint32_t frame = dpu.read(panel + kPanelFrames), line = min(dpu.read(panel + kPanelLines), totalLines);
    const uint64_t now = mach_absolute_time();
    if (dpu.read(panel + kPanelFrames) == frame) return {frame, line, microseconds(now)};
  }
}

// 接口的帧计数在一帧的第 0 行加一，行计数从那里开始
void watchPanel(void *, wait_result_t) {
  uint64_t slack;
  nanoseconds_to_absolutetime(30000, &slack);
  panel_timing::Pacer pacer = {};
  panel_timing::RateWatch watch = {};
  uint32_t last = 0;
  uint64_t stopped = 0;                    // 停住的那一帧从什么时候开始，0 表示没有停
  bool steady = false;                     // steady：last 是刚刚处理过的那次刷新
  for (;;) {
    if (!wanted && !urgent) {
      steady = false;
      assert_wait(const_cast<bool *>(&wanted), THREAD_UNINT);
      if (wanted || urgent) clear_wait(current_thread(), THREAD_AWAKENED);
      thread_block(THREAD_CONTINUE_NULL);
      continue;
    }
    // 先读行再读帧：两次读数之间正好换了一帧时，只会醒早，不会睡过一整帧
    const uint32_t line = min(dpu.read(panel + kPanelLines), totalLines), frame = dpu.read(panel + kPanelFrames);
    const uint64_t now = mach_absolute_time(), due = now + pacer.next(now, frame, line, totalLines, framePeriod, slack);
    if (pacer.stalled && !stopped) {
      stopped = pacer.since;
      stops = stops + 1;
      if (!(stops & (stops - 1))) LOG("the panel stopped at frame %u, line %u (%u times)", frame, line, stops);
    }
    clock_delay_until(due);
    const uint32_t reached = dpu.read(panel + kPanelFrames);
    if (reached == frame) continue;          // 醒早了，或者面板停住了
    if (stopped) {
      if (!(stops & (stops - 1))) LOG("the panel is running again after %llu us", microseconds(mach_absolute_time() - stopped));
      stopped = 0;
      steady = false;
      watch.restart();
    }
    // 应当正好过了一次刷新。多出来的那几次没有通知系统
    if (steady && reached - last > 1) __atomic_fetch_add(&missed, reached - last - 1, __ATOMIC_RELAXED);
    last = reached;
    steady = true;
    IOLockLock(lock);
    settle();
    IOLockUnlock(lock);
    const uint32_t passed = min(dpu.read(panel + kPanelLines), totalLines);
    const uint64_t woke = mach_absolute_time(), at = woke - framePeriod * passed / totalLines;
    if (woke - at > framePeriod / 4) __atomic_fetch_add(&tooLate, 1, __ATOMIC_RELAXED);
    lastRefresh = at;
    if (const uint32_t rate = watch.refresh(reached, microseconds(at), frameRate)) {
      LOG("panel refreshes at %u.%03u Hz now, was %u.%03u", rate / 1000, rate % 1000, frameRate / 1000, frameRate % 1000);
      setRate(rate);
    }
    if (auto call = refreshed; call && wanted) call(refreshedContext);
  }
}

bool startRefresh() {
  const uint32_t line = dpu.read(panel + kPanelLine) >> 16, frame = dpu.read(panel + kPanelFrame);
  totalLines = line ? frame / line : 0;
  if (!(dpu.read(panel) & 1) || totalLines < 2560 || totalLines > 4096) { LOG("not used: panel timing %u by %u", line, frame); return false; }
  // 量两段，结果一致才算数。读数之间可能被别的线程打断
  const auto first = position();
  auto from = first, to = first;
  uint32_t rate = 0, samples = 0;
  for (uint32_t last = 0; samples < 6 && !rate; samples++) {
    from = to;
    IOSleep(100);
    to = position();
    const uint32_t seen = panel_timing::nominal(panel_timing::rate(from, to, totalLines));
    if (seen && panel_timing::close(seen, last, 2)) rate = seen;
    last = seen;
  }
  if (!rate) { LOG("not used: %u frames in %llu us", to.frame - first.frame, to.us - first.us); return false; }
  setRate(rate);
  thread_t thread;
  if (kernel_thread_start(watchPanel, nullptr, &thread) != KERN_SUCCESS) return false;
  thread_deallocate(thread);
  LOG("panel refreshes at %u Hz, %u lines, measured %u mHz in %u parts", rate / 1000, totalLines, panel_timing::rate(first, to, totalLines), samples);
  return true;
}
}  // namespace

extern "C" {
void gts7l_scanout_start(uint64_t base, uint64_t rowBytes, uint64_t rows) {
  uint32_t mode = 0;
  if (!PE_parse_boot_argn("gts7l-flip", &mode, sizeof(mode)) || !mode || !isThisChip()) return;
  if (!dpu.adopt(mapPhysical(controller, controllerBytes, 0))) { LOG("cannot map"); return; }
  firstFrame = base;
  firstRow = rowBytes;
  screen.scanning = {base, rowBytes};
  screen.lines = rows;
  frameBytes = round_page_64(rowBytes * rows);
  logState();
  lock = IOLockAlloc();
  const bool found = lock && findPath();
  if (found) gts7l_color_start(dpu.base, path);
  // 先准备好交给插件的两帧。插件看映射有多长来决定写哪一块，运行中才发现建不出来，两边就会各写各的。
  // 它按没有取整的长度找第二块，所以一帧要正好占满整页
  const bool aligned = frameBytes == rowBytes * rows;
  if (found && aligned) both = IODeviceMemory::withRange(firstFrame, 2 * frameBytes);
  if (found && !both) LOG("not used: %s", aligned ? "no memory for two frames" : "a frame does not end on a page");
  const bool ready = both && startRefresh();
  active = ready && mode >= 2;
  direct = active && mode == 3 && startDirect();
  LOG("%s, frames at %llx and %llx, path %x, pipes %x", direct ? "direct" : active ? "two frames" : "one frame", firstFrame, firstFrame + frameBytes, path,
      flushBits);
}

// CPU 复制的画面和启动日志都写在第一块
void gts7l_scanout_show_first(void) {
  if (!active) return;
  IOLockLock(lock);
  turn.cancel();
  showCopy(0);
  IOLockUnlock(lock);
}

// 占有这个窗口，准备改它的映射。返回 false 表示屏幕还在用它、已经排在后面要用，或者别人正在改。
// 返回 true 以后它不能显示，直到 gts7l_scanout_finish
bool gts7l_scanout_claim(unsigned slot) {
  if (!active) return true;
  IOLockLock(lock);
  settle();
  const bool free = !(windows.changing >> slot & 1) && !screen.used(handoff::Windows::address(slot), handoff::Windows::bytes);
  if (free) windows.change(slot);
  IOLockUnlock(lock);
  return free;
}

// 占有这个窗口，并等到屏幕不再读它，因为里面的内存马上要还给系统。返回 false 表示等不到，屏幕还会接着读。用完也要 gts7l_scanout_finish
bool gts7l_scanout_vacate(unsigned slot) {
  if (!active) return true;
  const uint64_t at = handoff::Windows::address(slot);
  IOLockLock(lock);
  windows.change(slot);
  settle();
  if (screen.covers(screen.newest(), at, handoff::Windows::bytes)) show(firstFrame, firstRow);
  const bool left = waitFor([at] { return !screen.used(at, handoff::Windows::bytes); });
  IOLockUnlock(lock);
  return left;
}

// 不再占有。bytes 是映射好、可以显示的字节数，0 表示不能显示
void gts7l_scanout_finish(unsigned slot, uint32_t bytes) {
  if (!active) return;
  IOLockLock(lock);
  windows.finish(slot, bytes);
  IOLockUnlock(lock);
}

// 截图用：正在显示的画面离第一块多远
uint64_t gts7l_scanout_offset(void) {
  if (!active) return 0;
  IOLockLock(lock);
  const uint64_t shown = screen.newest().at;
  IOLockUnlock(lock);
  if (shown >= firstFrame && shown < firstFrame + 2 * frameBytes) return shown - firstFrame;
  native_legacy_direct_snapshot();
  return 0;
}

void gts7l_scanout_report(void) {
  static uint64_t seenFlips, seenWaits, seenTicks, seenLooks;
  if (!dpu.base) return;
  const uint32_t status = dpu.read(statusRegister);
  dpu.write(clearRegister, status & (kUnderrun | kRefresh));
  LOG("panel since last report: refresh %s, underrun %s", status & kRefresh ? "yes" : "no", status & kUnderrun ? "YES" : "no");
  if (!active) return;
  const uint64_t f = flips, w = waits, t = waitTicks, looks = waitLooks, longest = longestWait;
  longestWait = 0;
  uint32_t address = 0;
  for (uint32_t i = 0; i < pipeCount && !address; i++) if (addresses[i]) address = dpu.read(pipes[i].base + kPipeAddress);
  LOG("%llu flips, %llu waits of %llu us, longest %llu us, %llu looks; %llu never took effect, %llu late refresh calls, %llu missed, %u stops, "
      "%llu outdated, %llu refused, %llu not usable and replaced by the boot picture; address %08x",
      f - seenFlips, w - seenWaits, w > seenWaits ? microseconds(t - seenTicks) / (w - seenWaits) : 0, microseconds(longest), looks - seenLooks, stuck, tooLate,
      missed, stops, outdated, refused, unusable, address);
  // 屏幕上真正的节奏。面板 120 赫兹时，稳定的 60 帧内容应当都在“2”里。queued 是上一帧还没有生效时又来的，replaced 是其中没有上过屏幕的
  static panel_timing::FlipStats old;
  static uint32_t seenWaited, seenReplaced;
  IOLockLock(lock);
  const panel_timing::FlipStats r = rhythm;
  const uint32_t waited = screen.waited, replaced = screen.replaced;
  IOLockUnlock(lock);
  LOG("shown: %u frames measured, refreshes between them 1: %u, 2: %u, 3: %u, 4: %u, up to 12: %u, more: %u; %u late; %u more at an unclear time; "
      "%u queued, %u of them replaced",
      r.measured - old.measured, r.gaps[0] - old.gaps[0], r.gaps[1] - old.gaps[1], r.gaps[2] - old.gaps[2], r.gaps[3] - old.gaps[3], r.gaps[4] - old.gaps[4],
      r.gaps[5] - old.gaps[5], r.late - old.late, r.unclear - old.unclear, waited - seenWaited, replaced - seenReplaced);
  old = r;
  seenWaited = waited, seenReplaced = replaced;
  seenFlips = f, seenWaits = w, seenTicks = t, seenLooks = looks;
  if (!direct) return;
  static uint32_t seen[14];
  uint32_t n[14];
  for (uint32_t i = 0; i < 14; i++) n[i] = native_legacy_direct[i];
  const uint32_t held = n[9] - seen[9];
  LOG("direct: %u flips, %u mapped, %u refused, %u let go, %u copied instead, %u back; %u waited for the GPU %u us, longest %u; latch %u us, longest %u, %u late",
      n[0] - seen[0], n[1], n[2], n[6], n[7], n[8], held, held ? (n[10] - seen[10]) / held : 0, n[11], n[0] > seen[0] ? (n[5] - seen[5]) / (n[0] - seen[0]) : 0,
      n[4], n[3]);
  memcpy(seen, n, sizeof(seen));
  gts7l_display_memory_report();
}

// 插件按收到的序号决定写哪一块：奇数写第二块。它看到映射有两帧那么长才这样做
IOMemoryDescriptor *native_gop_handoff_memory(void) {
  IOMemoryDescriptor *one = component_gop_handoff_memory();
  if (!one || !active) return one;
  one->release();
  both->retain();
  return both;
}

static IOReturn takeSwap(task_t task, void *out, size_t outSize) {
  NGPSwap swap;
  memcpy(&swap, out, sizeof(swap));
  if (const uint64_t ticket = lendBlock(swap.sequence)) {
    swap.sequence = ticket;
    memcpy(out, &swap, sizeof(swap));
    return kIOReturnSuccess;
  }
  // 上一次切换没有生效，两块都可能还在屏幕上。这一帧算作失败，组件下一帧改由 CPU 复制；对插件说没有等到，它会接着等
  const NGPComplete failed = {swap.sequence, static_cast<uint32_t>(kIOReturnTimeout), 0};
  const IOReturn returned = component_gop_handoff_call(NGP_METHOD_COMPLETE_SWAP, task, &failed, sizeof(failed), nullptr, 0);
  if (const uint64_t n = stuck; !(n & (n - 1))) LOG("a flip did not take effect, frame %llu given back (%x), %llu so far", swap.sequence, returned, n);
  memset(out, 0, outSize);
  return kIOReturnTimeout;
}

static IOReturn finishSwap(task_t task, const void *in) {
  NGPComplete done;
  memcpy(&done, in, sizeof(done));
  const uint64_t ticket = done.sequence;
  done.sequence = handoff::Turn::sequence(ticket);
  // 组件放弃的一帧，插件之后仍可能说画完了。那时屏幕已经是更新的画面，不能换回去
  IOLockLock(lock);
  const bool current = turn.finish(ticket);
  IOLockUnlock(lock);
  if (!current) __atomic_fetch_add(&outdated, 1, __ATOMIC_RELAXED);
  // 组件收下以后会调用 gts7l_gpu_copy_complete，画面在那里换过去。这个调用一定在下面这句返回之前、在同一个线程里发生：
  // NativeGOPPresenter.cpp 的 handoffCall 直接调用 completeSwap，后者放开锁以后自己调用它，然后才返回成功，中间没有队列和定时器。
  // 所以返回以后画面还没有换，就是没有收下。组件改成先返回再通知时这里就不对了，build-gts7l-display.py 会检查并停下
  const IOReturn status = component_gop_handoff_call(NGP_METHOD_COMPLETE_SWAP, task, &done, sizeof(done), nullptr, 0);
  IOLockLock(lock);
  if (turn.refused(ticket)) __atomic_fetch_add(&refused, 1, __ATOMIC_RELAXED);
  IOLockUnlock(lock);
  return status;
}

void gts7l_gpu_copy_complete(void *display, int status) {
  if (active) {
    IOLockLock(lock);
    if (const int which = turn.accepted(!status); which >= 0) showCopy(static_cast<uint32_t>(which));
    IOLockUnlock(lock);
  }
  native_legacy_gpu_complete(display, status);
}

IOReturn native_gop_handoff_call(uint32_t method, task_t task, const void *in, size_t inSize, void *out, size_t outSize) {
  if (active && method == NGP_METHOD_COMPLETE_SWAP && in && inSize == sizeof(NGPComplete) && !outSize) return finishSwap(task, in);
  const IOReturn status = component_gop_handoff_call(method, task, in, inSize, out, outSize);
  return active && method == NGP_METHOD_WAIT_SWAP && status == kIOReturnSuccess ? takeSwap(task, out, outSize) : status;
}

// 返回非 0 时显示组件自己用定时器
int sheng_dpu_vblank_register(void (*callback)(void *), void *context) {
  if (!active) return -1;
  refreshed = nullptr;
  refreshedContext = context;
  barrier();
  refreshed = callback;
  return 0;
}

void sheng_dpu_vblank_arm(bool enable) {
  if (wanted == enable) return;
  wanted = enable;
  if (enable) thread_wakeup(const_cast<bool *>(&wanted));
}

uint64_t sheng_dpu_vblank_last_abs(void) { return lastRefresh; }
}
