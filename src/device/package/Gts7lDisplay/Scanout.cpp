// SPDX-License-Identifier: MIT
// 换画面，以及屏幕真实的刷新时刻。
//
// 引导程序让显示控制器（DPU）一直读同一块内存。换画面时只改显示管道的取数地址并提交，DPU 在两次刷新之间换过去，其余设置保持
// 引导程序的样子；寄存器和预期有任何不同就不启用。有两种用法：
//   直接显示  DPU 直接读系统画好的画面，不用复制。内存页是分散的，由 DisplayMemory.cpp 映射成连续的
//   两块轮流  GPU 把画面复制到引导程序留下的内存，那里放得下两帧，写完后面那块再换过去。直接显示不能用时走这条路
//
// 换画面和交给系统的刷新时刻要对齐：系统收到刷新通知后开始画下一帧，这时上一次切换已经生效，前一块可以写了。
// 时刻由面板接口的行计数推算，没有用 DPU 的中断。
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
bool gts7l_scanout_reading(uint64_t address);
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
IOLock *lock;
uint64_t shown;                     // 最近一次提交的画面的地址
uint64_t before[2];                 // 它生效之前还可能在屏幕上的画面，0 表示没有
IODeviceMemory *both;               // 两帧，交给插件
handoff::Turn turn;
volatile uint64_t flips, waits, waitTicks, longestWait, stuck, tooLate, outdated;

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

// 从下一次刷新起显示这个地址的画面，row 是一行的字节数
void show(uint64_t frame, uint64_t row) {
  IOLockLock(lock);
  if (pending()) {
    before[1] = shown;              // 上一次提交还没生效就被替换，它也可能正好在这时生效
  } else {
    before[0] = shown;
    before[1] = 0;
  }
  for (uint32_t i = 0; i < pipeCount; i++) {
    if (!addresses[i]) continue;
    dpu.write(pipes[i].base + kPipeAddress, static_cast<uint32_t>(frame + (addresses[i] - firstFrame)));
    dpu.write(pipes[i].base + kPipeStride, static_cast<uint32_t>(row));
  }
  dpu.write(path + kPathFlush, flushBits);
  shown = frame;
  __atomic_fetch_add(&flips, 1, __ATOMIC_RELAXED);
  IOLockUnlock(lock);
}

void showCopy(uint32_t which) {
  if (const uint64_t frame = firstFrame + which * frameBytes; frame != shown) show(frame, firstRow);
}

// 上一次切换生效之前，GPU 要写的那块还在屏幕上。返回 false 表示一直没有生效，那块内存不能写
bool waitForTurn() {
  if (!pending()) return true;
  const uint64_t began = mach_absolute_time();
  const bool taken = handoff::flipTaken(pending, [](unsigned us) { IODelay(us); }, [](unsigned ms) { IOSleep(ms); });
  const uint64_t took = mach_absolute_time() - began;
  __atomic_fetch_add(&waits, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add(&waitTicks, took, __ATOMIC_RELAXED);
  if (took > longestWait) longestWait = took;
  if (!taken) __atomic_fetch_add(&stuck, 1, __ATOMIC_RELAXED);
  return taken;
}

// ---- 直接显示 ----

bool backendStart(void *, uint32_t width, uint32_t height, uint32_t) {
  LOG("the display fetches the system's frames, %ux%u", width, height);
  return true;
}

// 组件只交来铺满屏幕的一层 BGRA。回到引导程序的内存时也走这里。
// 系统的画面带透明度，不用处理：引导程序把混合器设成了固定的不透明（读到的混合方式是 0x400，透明度 0x00ff0000）
bool backendPresent(void *, const native_dpu::LayerDesc *layer, uint32_t count, bool, uint64_t *) {
  turn.cancel();
  if (count != 1 || !layer || !layer->active || layer->format != native_dpu::kFmtBgra8 || layer->ubwc.active || !layer->stride || layer->stride > 0xffff) {
    static uint32_t times;
    if (times++; !(times & (times - 1)))
      LOG("unexpected layer: %u, format %08x stride %u (%u times)", count, count && layer ? layer->format : 0, count && layer ? layer->stride : 0, times);
    // 返回 false 组件会按别的芯片的位置写寄存器，所以只能说接受了。组件以为原来的画面不再显示，随后会把那块内存还给系统，
    // 因此不能停在原来的画面上，要换到引导程序留下的内存，它一直有效
    show(firstFrame, firstRow);
    return true;
  }
  show(layer->iova, layer->stride);
  if (layer->iova != firstFrame) gts7l_display_frame_shown();
  return true;
}

bool backendLatched(void *, uint64_t *) { return !pending(); }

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
void gts7l_scanout_start(uint64_t base, uint64_t rowBytes, uint64_t rows) {
  uint32_t mode = 0;
  if (!PE_parse_boot_argn("gts7l-flip", &mode, sizeof(mode)) || !mode || !isThisChip()) return;
  if (!dpu.adopt(mapPhysical(controller, controllerBytes, 0))) { LOG("cannot map"); return; }
  firstFrame = shown = base;
  firstRow = rowBytes;
  frameBytes = round_page_64(rowBytes * rows);
  logState();
  lock = IOLockAlloc();
  const bool found = lock && findPath();
  if (found) gts7l_color_start(dpu.base, path);
  // 先准备好交给插件的两帧。插件看映射有多长来决定写哪一块，运行中才发现建不出来，两边就会各写各的
  if (found) both = IODeviceMemory::withRange(firstFrame, 2 * frameBytes);
  if (found && !both) LOG("not used: no memory for two frames");
  const bool ready = both && startRefresh();
  active = ready && mode >= 2;
  direct = active && mode == 3 && startDirect();
  LOG("%s, frames at %llx and %llx, path %x, pipes %x", direct ? "direct" : active ? "two frames" : "one frame", firstFrame, firstFrame + frameBytes, path,
      flushBits);
}

// CPU 复制的画面和启动日志都写在第一块
void gts7l_scanout_show_first(void) {
  if (!active) return;
  turn.cancel();
  showCopy(0);
}

// 屏幕上现在是不是这块画面，包括已经被替换但新的还没生效
bool gts7l_scanout_reading(uint64_t address) {
  if (!active || !address) return false;
  IOLockLock(lock);
  const bool reading = address == shown || ((address == before[0] || address == before[1]) && pending());
  IOLockUnlock(lock);
  return reading;
}

// 截图用：正在显示的画面离第一块多远
uint64_t gts7l_scanout_offset(void) {
  if (!active) return 0;
  if (shown >= firstFrame && shown < firstFrame + 2 * frameBytes) return shown - firstFrame;
  native_legacy_direct_snapshot();
  return 0;
}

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
  LOG("%llu flips, %llu waits of %llu us, longest %llu us; %llu never took effect, %llu late refresh calls, %llu outdated; address %08x",
      f - seenFlips, w - seenWaits, w > seenWaits ? microseconds(t - seenTicks) / (w - seenWaits) : 0, microseconds(longest), stuck, tooLate, outdated, address);
  seenFlips = f, seenWaits = w, seenTicks = t;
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

// 插件按帧的序号决定写哪一块：奇数写第二块。它看到映射有两帧那么长才这样做
IOMemoryDescriptor *native_gop_handoff_memory(void) {
  IOMemoryDescriptor *one = component_gop_handoff_memory();
  if (!one || !active) return one;
  one->release();
  both->retain();
  return both;
}

IOReturn native_gop_handoff_call(uint32_t method, task_t task, const void *in, size_t inSize, void *out, size_t outSize) {
  if (active && method == NGP_METHOD_COMPLETE_SWAP && in && inSize == sizeof(NGPComplete)) {
    NGPComplete done;
    memcpy(&done, in, sizeof(done));
    // 组件放弃的一帧，插件之后仍可能说画完了。那时屏幕已经是更新的画面，不能换回去
    if (turn.finish(done.sequence)) {
      if (!done.status) showCopy(done.sequence & 1);
    } else {
      __atomic_fetch_add(&outdated, 1, __ATOMIC_RELAXED);
    }
  }
  const IOReturn status = component_gop_handoff_call(method, task, in, inSize, out, outSize);
  if (active && method == NGP_METHOD_WAIT_SWAP && status == kIOReturnSuccess) {
    NGPSwap swap;
    memcpy(&swap, out, sizeof(swap));
    if (!waitForTurn()) {
      // 上一次切换没有生效，插件要写的那块可能还在屏幕上。这一帧算作失败，组件下一帧改由 CPU 复制；对插件说没有等到，它会接着等
      const NGPComplete failed = {swap.sequence, static_cast<uint32_t>(kIOReturnTimeout), 0};
      const IOReturn returned = component_gop_handoff_call(NGP_METHOD_COMPLETE_SWAP, task, &failed, sizeof(failed), nullptr, 0);
      if (const uint64_t n = stuck; !(n & (n - 1))) LOG("a flip did not take effect, frame %llu given back (%x), %llu so far", swap.sequence, returned, n);
      memset(out, 0, outSize);
      return kIOReturnTimeout;
    }
    turn.deliver(swap.sequence);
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
