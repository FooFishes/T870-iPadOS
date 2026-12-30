// SPDX-License-Identifier: MIT
// 两块画面轮流显示，以及屏幕真实的刷新时刻。
//
// 引导程序让显示控制器（DPU）一直读同一块内存。GPU 直接往里写时，屏幕会一半新一半旧。留给显示的内存还放得下第二帧，
// 所以 GPU 写后面那块，写完再让 DPU 在刷新的间隙换过去。只改显示管道的取数地址并提交，其余设置保持引导程序的样子；
// 寄存器和预期有任何不同就不启用，仍然只用一块。
//
// 换画面和交给系统的刷新时刻要对齐：系统收到刷新通知后开始画下一帧，这时上一次切换已经生效，前一块可以写了。
// 时刻由面板接口的行计数推算，没有用 DPU 的中断。
//
// 启动参数
//   gts7l-flip=1   只记录 DPU 的状态
//   gts7l-flip=2   启用
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "../Common/Registers.h"
#include "NativeGOPWire.h"

#define LOG(format, ...) IOLog("Gts7lScanout: " format "\n", ##__VA_ARGS__)

extern "C" {
// NativeGOPPresenter.cpp 里的同名函数，编译时改了名，由这里包一层
IOReturn component_gop_handoff_call(uint32_t method, task_t task, const void *in, size_t inSize, void *out, size_t outSize);
IOMemoryDescriptor *component_gop_handoff_memory(void);
IOReturn native_gop_handoff_call(uint32_t method, task_t task, const void *in, size_t inSize, void *out, size_t outSize);
IOMemoryDescriptor *native_gop_handoff_memory(void);
// 显示组件（NativeLegacyDisplay.cpp）查询硬件刷新时刻的接口，名字是它定的
int sheng_dpu_vblank_register(void (*callback)(void *), void *context);
void sheng_dpu_vblank_arm(bool enable);
uint64_t sheng_dpu_vblank_last_abs(void);
void gts7l_color_start(volatile uint32_t *controller, uint32_t path);   // ColorMatch.cpp
void gts7l_scanout_start(uint64_t base, uint64_t bytes);
void gts7l_scanout_show_first(void);
void gts7l_scanout_report(void);
uint64_t gts7l_scanout_offset(void);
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
bool active;                        // 两块画面都在用
uint64_t firstFrame, frameBytes;
uint32_t addresses[pipeCount];      // 显示第一块时各管道的取数地址，0 表示没有用这个管道
uint32_t path, flushBits;
IOLock *lock;
uint32_t shown;                     // 最近一次提交的是哪一块
volatile uint64_t flips, waits, waitTicks, longestWait, stuck, tooLate;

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

// 从下一次刷新起显示第 which 块
void show(uint32_t which) {
  IOLockLock(lock);
  if (which != shown) {
    for (uint32_t i = 0; i < pipeCount; i++)
      if (addresses[i]) dpu.write(pipes[i].base + kPipeAddress, static_cast<uint32_t>(addresses[i] + which * frameBytes));
    dpu.write(path + kPathFlush, flushBits);
    shown = which;
    __atomic_fetch_add(&flips, 1, __ATOMIC_RELAXED);
  }
  IOLockUnlock(lock);
}

// 上一次切换生效之前，GPU 要写的那块还在屏幕上
void waitForTurn(uint32_t target) {
  if (!pending()) return;
  const uint64_t began = mach_absolute_time();
  unsigned tries = 0;
  while (pending() && ++tries < 40) IODelay(500);
  const uint64_t took = mach_absolute_time() - began;
  __atomic_fetch_add(&waits, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add(&waitTicks, took, __ATOMIC_RELAXED);
  if (took > longestWait) longestWait = took;
  if (tries >= 40) __atomic_fetch_add(&stuck, 1, __ATOMIC_RELAXED);
}

// ---- 刷新时刻 ----

void (*volatile refreshed)(void *);
void *volatile refreshedContext;
volatile bool wanted;
volatile uint64_t lastRefresh;
uint64_t framePeriod;               // mach 时间
uint32_t totalLines;

// 接口的帧计数在一帧的第 0 行加一，行计数从那里开始
void watchPanel(void *, wait_result_t) {
  uint64_t slack;
  nanoseconds_to_absolutetime(30000, &slack);
  for (;;) {
    if (!wanted) {
      assert_wait(const_cast<bool *>(&wanted), THREAD_UNINT);
      if (wanted) clear_wait(current_thread(), THREAD_AWAKENED);
      thread_block(THREAD_CONTINUE_NULL);
      continue;
    }
    const uint32_t frame = dpu.read(panel + kPanelFrames), line = min(dpu.read(panel + kPanelLines), totalLines);
    const uint64_t now = mach_absolute_time(), due = now + framePeriod * (totalLines - line) / totalLines + slack;
    clock_delay_until(due);
    if (dpu.read(panel + kPanelFrames) == frame) continue;   // 醒早了
    const uint32_t passed = min(dpu.read(panel + kPanelLines), totalLines);
    const uint64_t woke = mach_absolute_time(), at = woke - framePeriod * passed / totalLines;
    if (woke - at > framePeriod / 4) __atomic_fetch_add(&tooLate, 1, __ATOMIC_RELAXED);
    lastRefresh = at;
    if (auto call = refreshed; call && wanted) call(refreshedContext);
  }
}

bool startRefresh() {
  const uint32_t line = dpu.read(panel + kPanelLine) >> 16, frame = dpu.read(panel + kPanelFrame);
  totalLines = line ? frame / line : 0;
  if (!(dpu.read(panel) & 1) || totalLines < 2560 || totalLines > 4096) { LOG("not used: panel timing %u by %u", line, frame); return false; }
  const uint32_t first = dpu.read(panel + kPanelFrames);
  const uint64_t began = mach_absolute_time();
  IOSleep(200);
  const uint32_t frames = dpu.read(panel + kPanelFrames) - first, hz = frames >= 22 ? 120 : 60;
  if (frames < 10) { LOG("not used: %u frames in %llu us", frames, microseconds(mach_absolute_time() - began)); return false; }
  nanoseconds_to_absolutetime(NSEC_PER_SEC / hz, &framePeriod);
  thread_t thread;
  if (kernel_thread_start(watchPanel, nullptr, &thread) != KERN_SUCCESS) return false;
  thread_deallocate(thread);
  LOG("panel refreshes at %u Hz, %u lines", hz, totalLines);
  return true;
}
}  // namespace

extern "C" {
void gts7l_scanout_start(uint64_t base, uint64_t bytes) {
  uint32_t mode = 0;
  if (!PE_parse_boot_argn("gts7l-flip", &mode, sizeof(mode)) || !mode || !isThisChip()) return;
  if (!dpu.adopt(mapPhysical(controller, controllerBytes, 0))) { LOG("cannot map"); return; }
  firstFrame = base;
  frameBytes = round_page_64(bytes);
  logState();
  lock = IOLockAlloc();
  const bool found = lock && findPath();
  if (found) gts7l_color_start(dpu.base, path);
  const bool ready = found && startRefresh();
  active = ready && mode == 2;
  LOG("%s, frames at %llx and %llx, path %x, pipes %x", active ? "two frames" : "one frame", firstFrame, firstFrame + frameBytes, path, flushBits);
}

// CPU 复制的画面和启动日志都写在第一块
void gts7l_scanout_show_first(void) { if (active) show(0); }

uint64_t gts7l_scanout_offset(void) { return active ? shown * frameBytes : 0; }

void gts7l_scanout_report(void) {
  static uint64_t seenFlips, seenWaits, seenTicks;
  if (!dpu.base) return;
  const uint32_t status = dpu.read(statusRegister);
  dpu.write(clearRegister, status & (kUnderrun | kRefresh));
  LOG("panel since last report: refresh %s, underrun %s", status & kRefresh ? "yes" : "no", status & kUnderrun ? "YES" : "no");
  if (!active) return;
  const uint64_t f = flips, w = waits, t = waitTicks, longest = longestWait;
  longestWait = 0;
  uint32_t address = 0;
  for (uint32_t i = 0; i < pipeCount && !address; i++) if (addresses[i]) address = dpu.read(pipes[i].base + kPipeAddress);
  LOG("%llu flips, %llu waits of %llu us, longest %llu us; %llu never took effect, %llu late refresh calls; address %08x", f - seenFlips, w - seenWaits,
      w > seenWaits ? microseconds(t - seenTicks) / (w - seenWaits) : 0, microseconds(longest), stuck, tooLate, address);
  seenFlips = f, seenWaits = w, seenTicks = t;
}

// 插件按帧的序号决定写哪一块：奇数写第二块。它看到映射有两帧那么长才这样做
IOMemoryDescriptor *native_gop_handoff_memory(void) {
  IOMemoryDescriptor *one = component_gop_handoff_memory();
  if (!one || !active) return one;
  IODeviceMemory *both = IODeviceMemory::withRange(firstFrame, 2 * frameBytes);
  if (!both) return one;
  one->release();
  return both;
}

IOReturn native_gop_handoff_call(uint32_t method, task_t task, const void *in, size_t inSize, void *out, size_t outSize) {
  if (active && method == NGP_METHOD_COMPLETE_SWAP && in && inSize == sizeof(NGPComplete)) {
    NGPComplete done;
    memcpy(&done, in, sizeof(done));
    if (!done.status) show(done.sequence & 1);
  }
  const IOReturn status = component_gop_handoff_call(method, task, in, inSize, out, outSize);
  if (active && method == NGP_METHOD_WAIT_SWAP && status == kIOReturnSuccess) {
    NGPSwap swap;
    memcpy(&swap, out, sizeof(swap));
    waitForTurn(swap.sequence & 1);
  }
  return status;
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
