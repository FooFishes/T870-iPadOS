// SPDX-License-Identifier: MIT
// 让显示控制器（DPU）能读到系统的任何一块画面。
//
// 引导程序让 DPU 经过 SMMU 但不转换地址，它只能读物理上连续的内存；系统的画面由分散的内存页组成。这里换成我们的映射表：
// 引导程序留给显示的内存地址不变，另外有四个窗口，每个对应一块画面。切换登记的那一刻 DPU 正在读，两种走法得到的地址相同，画面不会中断。
//
// 窗口的数量和大小由显示组件（NativeLegacyDisplay.cpp）规定，它决定哪块画面用哪个窗口。
#include <IOKit/IOBufferMemoryDescriptor.h>
#include "../Common/SmmuBank.h"
#include "SlotTable.h"

#define LOG(format, ...) IOLog("Gts7lDisplayMemory: " format "\n", ##__VA_ARGS__)

extern "C" {
// 组件按这两个名字查找。最高位表示可以使用
volatile uint32_t native_ufs_dpu_state;
uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count);
bool gts7l_display_memory_start(uint64_t base, uint64_t end);
void gts7l_display_memory_report(void);
bool gts7l_scanout_reading(uint64_t address);                            // Scanout.cpp
}

namespace {
constexpr uint32_t windows = 0x40000000, windowBytes = 32u << 20, windowCount = 4;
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
uint32_t inUse, invalid;                                 // 拒绝过几次：窗口还在屏幕上；页的地址不对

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

extern "C" uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count) {
  if (!native_ufs_dpu_state || slot >= windowCount || !count || count > windowBytes / slots::pageBytes) return 0;
  const uint32_t at = windows + slot * windowBytes;
  uint64_t pause;
  nanoseconds_to_absolutetime(NSEC_PER_SEC, &pause);
  // 返回 0 时组件改用复制的办法显示这一帧。少数几次拒绝会自己恢复，所以只记录第 1、2、4、8…次
  const auto worthLogging = [](uint32_t n) { return (n & (n - 1)) == 0; };
  // 正常情况下组件只会选空闲的窗口
  if (gts7l_scanout_reading(at)) {
    if (worthLogging(++inUse)) LOG("window %u is still on the screen, not changed (%u times)", slot, inUse);
    return 0;
  }
  const bool broken = guard.broken;
  if (!guard.usable(mach_absolute_time(), pause, [] { barrier(); return bank.refresh(); })) return 0;
  if (broken) LOG("translations can be refreshed again after %u failures", guard.failures);
  if (!slots::point(tables, config.table_physical, layout.table_pages, at, pages, count)) {
    if (worthLogging(++invalid)) LOG("window %u: a page is not usable, nothing changed (%u times)", slot, invalid);
    return 0;
  }
  barrier();
  if (bank.refresh()) return at;
  // 不知道硬件现在用哪一份。这个窗口没有在显示，让它指回一直有效的内存，画面不再占用时可以放心释放
  guard.failed(mach_absolute_time(), pause);
  slots::pointRange(tables, config.table_physical, layout.table_pages, at, bootFrames, windowBytes / slots::pageBytes);
  barrier();
  if (worthLogging(guard.failures)) LOG("window %u: translations not refreshed (phase %u, %u polls), copying frames instead (%u times)", slot, bank.result.phase, bank.result.poll_reads, guard.failures);
  return 0;
}

extern "C" void gts7l_display_memory_report(void) {
  if (!native_ufs_dpu_state || !(bank.fault() & SmmuBank::faultBits)) return;
  LOG("fault %08x at %llx, reason %08x", bank.fault(), bank.faultAddress(), bank.faultReason());
  bank.clearFault();
}
