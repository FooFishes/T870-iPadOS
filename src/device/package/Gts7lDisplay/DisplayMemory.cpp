// SPDX-License-Identifier: MIT
// 让显示控制器（DPU）能读到系统的任何一块画面。
//
// 引导程序让 DPU 经过 SMMU 但不转换地址，它只能读物理上连续的内存；系统的画面由分散的内存页组成。这里换成我们的映射表：
// 引导程序留给显示的内存地址不变，另外有四个窗口，每个对应一块画面。切换登记的那一刻 DPU 正在读，两种走法得到的地址相同，画面不会中断。
//
// 窗口的数量和大小由显示组件（NativeLegacyDisplay.cpp）规定，它决定哪块画面用哪个窗口。
#include <IOKit/IOBufferMemoryDescriptor.h>
#include "../Common/SmmuBank.h"
#include "Handoff.h"
#include "SlotTable.h"

#define LOG(format, ...) IOLog("Gts7lDisplayMemory: " format "\n", ##__VA_ARGS__)

extern "C" {
// 组件按这两个名字查找。最高位表示可以使用
volatile uint32_t native_ufs_dpu_state;
uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count, IOMemoryDescriptor *memory);   // 最后一个参数由编译脚本加上
void native_dpu_set_scanout_slot(unsigned slot, uint64_t physical);
bool gts7l_display_memory_start(uint64_t base, uint64_t end);
void gts7l_display_memory_report(void);
bool gts7l_scanout_claim(unsigned slot);                                 // Scanout.cpp，含义见那里
bool gts7l_scanout_vacate(unsigned slot);
void gts7l_scanout_finish(unsigned slot, uint32_t bytes);
}

namespace {
constexpr uint32_t windows = handoff::Windows::first, windowBytes = handoff::Windows::bytes, windowCount = handoff::Windows::count;
constexpr uint32_t tableBytes = 0x80000;
constexpr uint16_t stream = 0x820;                       // 登记表里已有它，由引导程序写入
constexpr unsigned firstBank = 16, addressSpaceId = 0x1d;

IOBufferMemoryDescriptor *tableMemory;
volatile uint64_t *tables;
ArmSmmu4KConfig config;
ArmSmmu4KResult layout;
SmmuBank bank;
uint64_t bootFrames;                                     // 引导程序留给显示的内存，一直有效
slots::SyncGuard guard;
uint32_t doubtful;                                       // 每个窗口一位：改过，但是没有同步成功，也还没有指回 bootFrames
uint32_t inUse, invalid, forced;                         // 次数：窗口还在屏幕上，拒绝；页的地址不对，拒绝；屏幕一直不离开，强行指走
// 每个窗口里的画面，驱动自己也固定一份。组件释放时不听我们的结果：面板停住，同步又失败时，硬件还会读那些页，
// 靠这一份引用，它们才不会还给系统。确认屏幕离开，或者同步成功以后才放开；一直确认不了就一直留着，也不再直接显示
IOMemoryDescriptor *frames[windowCount];
uint32_t orphaned;                                       // 每个窗口一位：组件已经释放，这里还不能放开

bool keep(unsigned slot, IOMemoryDescriptor *memory) {
  if (memory->prepare() != kIOReturnSuccess) return false;
  memory->retain();
  frames[slot] = memory;
  return true;
}
void letGo(unsigned slot) {
  orphaned &= ~(1u << slot);
  if (!frames[slot]) return;
  frames[slot]->complete();
  OSSafeReleaseNULL(frames[slot]);
}

// 少数几次失败会自己恢复，所以只记录第 1、2、4、8…次
bool worthLogging(uint32_t n) { return (n & (n - 1)) == 0; }

// 让 doubtful 里的窗口都指回一直有效的内存。返回 false 表示映射表已经损坏，指不回去
bool restoreDoubtful() {
  for (uint32_t slot = 0; slot < windowCount; slot++)
    if (doubtful >> slot & 1 && slots::pointRange(tables, config.table_physical, layout.table_pages, windows + slot * windowBytes, bootFrames, windowBytes / slots::pageBytes))
      doubtful &= ~(1u << slot);
  barrier();
  return !doubtful;
}

uint64_t retryPause() {
  uint64_t pause;
  nanoseconds_to_absolutetime(NSEC_PER_SEC, &pause);
  return pause;
}

// 刚改过的窗口没有同步成功：不知道硬件现在用哪一份。它没有在显示，指回去以后，里面的画面可以放心释放
void giveUp(unsigned slot) {
  guard.failed(mach_absolute_time(), retryPause());
  doubtful |= 1u << slot;
  const bool restored = restoreDoubtful();
  if (worthLogging(guard.failures))
    LOG("window %u: translations not refreshed (phase %u, %u polls), %s, copying frames instead (%u times)", slot, bank.result.phase, bank.result.poll_reads,
        restored ? "points at the boot frames again" : "could NOT be pointed back", guard.failures);
}

bool buildTables(uint64_t base, uint64_t end) {
  tableMemory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) |
    static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) | static_cast<IOOptionBits>(kIOMapWriteCombineCache), tableBytes, PAGE_SIZE);
  IOByteCount length = 0;
  const uint64_t physical = tableMemory ? tableMemory->getPhysicalSegment(0, &length, kIOMemoryMapperNone) : 0;
  if (!physical || length < tableBytes) return false;
  // 窗口先都指向引导程序的画面：即使用错了，看到的也只是旧画面
  ArmSmmu4KRange ranges[windowCount + 1];
  for (uint32_t i = 0; i < windowCount; i++) ranges[i] = {windows + i * windowBytes, base, windowBytes, ArmSmmu4KRead, 0, 2};
  ranges[windowCount] = {base, base, end - base, ArmSmmu4KRead, 0, 2};
  bootFrames = base;
  config = {32, 36, physical, (windowCount * windowBytes + (end - base)) / slots::pageBytes};
  auto *words = static_cast<uint64_t *>(tableMemory->getBytesNoCopy());
  const ArmSmmu4KStatus status = ArmSmmu4KBuild(&config, ranges, windowCount + 1, words, tableBytes / slots::pageBytes, &layout);
  tables = words;
  barrier();
  LOG("tables at %llx: status %d, %zu of %u pages", physical, status, layout.table_pages, tableBytes / slots::pageBytes);
  return status == ArmSmmu4KSuccess;
}

bool switchOver() {
  if (!bank.readTable()) return false;
  int entry = -1;
  for (unsigned i = 0; i < bank.entries; i++) if (gpu_smr_overlaps(bank.smr[i], stream, 0)) entry = entry < 0 ? static_cast<int>(i) : -2;
  if (entry < 0) { LOG("not used: display stream %s", entry == -1 ? "not registered" : "registered twice"); return false; }
  const bool ready = bank.program(&config, &layout, firstBank, addressSpaceId);
  LOG("bank %u: status %d phase %u, sctlr %08x ttbr %llx", bank.number, bank.status, bank.result.phase, bank.result.readback.sctlr, bank.result.readback.ttbr0);
  if (!ready) return false;
  const uint32_t match = bank.smr[entry];
  const bool attached = bank.attach(static_cast<unsigned>(entry), match);
  LOG("entry %d: %08x -> %08x, now %08x", entry, match, bank.s2cr[entry], bank.smmu.read(smmuTarget + 4 * static_cast<unsigned>(entry)));
  if (!attached) return false;
  IOSleep(50);   // 几帧之后再看
  if (!(bank.fault() & SmmuBank::faultBits)) return true;
  LOG("fault %08x at %llx, reason %08x: back to the old way", bank.fault(), bank.faultAddress(), bank.faultReason());
  bank.detach(static_cast<unsigned>(entry), match);
  return false;
}
}  // namespace

extern "C" bool gts7l_display_memory_start(uint64_t base, uint64_t end) {
  if (base < windows + windowCount * windowBytes || end - base < windowBytes || !buildTables(base, end)) return false;
  gts7l_smmu_lock();
  const bool ok = switchOver();
  gts7l_smmu_unlock();
  if (ok) native_ufs_dpu_state = 1u << 31;
  return ok;
}

// 改一个已经占有的窗口
static bool change(unsigned slot, const uint64_t *pages, unsigned count, IOMemoryDescriptor *memory) {
  letGo(slot);   // 屏幕已经离开，以前没能放开的现在可以了
  const bool broken = guard.broken;
  if (!guard.usable(mach_absolute_time(), retryPause(), [] { return restoreDoubtful() && bank.refresh(); })) return false;
  if (broken) {
    LOG("translations can be refreshed again after %u failures, windows %x can be released", guard.failures, orphaned);
    for (unsigned i = 0; i < windowCount; i++) if (orphaned >> i & 1) letGo(i);
  }
  if (!keep(slot, memory)) return false;
  if (!slots::point(tables, config.table_physical, layout.table_pages, windows + slot * windowBytes, pages, count)) {
    if (worthLogging(++invalid)) LOG("window %u: a page is not usable, nothing changed (%u times)", slot, invalid);
    letGo(slot);
    return false;
  }
  barrier();
  if (bank.refresh()) return true;
  giveUp(slot);
  letGo(slot);   // 这个窗口还没有显示过，硬件不会读
  return false;
}

// 让第 slot 个窗口指向 memory 的这些页，返回窗口的地址。返回 0 时组件改用复制的办法显示这一帧，并释放这些内存页
extern "C" uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count, IOMemoryDescriptor *memory) {
  if (!native_ufs_dpu_state || slot >= windowCount || !count || count > windowBytes / slots::pageBytes || !memory) return 0;
  // 正常情况下组件只会选空闲的窗口。从这里到映射改好为止，Scanout.cpp 不会显示这个窗口
  if (!gts7l_scanout_claim(slot)) {
    if (worthLogging(++inUse)) LOG("window %u is still on the screen, not changed (%u times)", slot, inUse);
    return 0;
  }
  const bool ok = change(slot, pages, count, memory);
  gts7l_scanout_finish(slot, ok ? count * static_cast<uint32_t>(slots::pageBytes) : 0);
  return ok ? windows + slot * windowBytes : 0;
}

// 组件释放一个窗口里的画面之前调用，physical 是 0；映射好以后也会调用，那时不用做什么。
// 组件回到引导程序的画面时不等切换生效，就把窗口当作空闲，所以在这里等屏幕离开，通常不到一次刷新
extern "C" void native_dpu_set_scanout_slot(unsigned slot, uint64_t physical) {
  if (physical || !native_ufs_dpu_state || slot >= windowCount) return;
  bool safe = gts7l_scanout_vacate(slot);
  if (!safe) {
    // 面板停住了，等不到。组件还是会释放，所以不等屏幕离开，直接让这个窗口指向一直有效的内存
    doubtful |= 1u << slot;
    safe = restoreDoubtful() && bank.refresh();
    if (!safe) { guard.failed(mach_absolute_time(), retryPause()); orphaned |= 1u << slot; }
    if (worthLogging(++forced))
      LOG("window %u is still on the screen but its frame is released: %s (%u times)", slot, safe ? "shows the boot frame now" : "NOT detached, the driver keeps the frame", forced);
  }
  if (safe) letGo(slot);
  gts7l_scanout_finish(slot, 0);
}

extern "C" void gts7l_display_memory_report(void) {
  if (!native_ufs_dpu_state || !(bank.fault() & SmmuBank::faultBits)) return;
  LOG("fault %08x at %llx, reason %08x", bank.fault(), bank.faultAddress(), bank.faultReason());
  bank.clearFault();
}
