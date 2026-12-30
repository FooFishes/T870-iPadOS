// SPDX-License-Identifier: MIT
// SM-T870 的 Wi-Fi（QCA6390）。链路由 Gts7lPcie 建立；驱动是 Linux 的 ath11k 和 mac80211，经上游组件 Ath12kWifi 的适配层在内核里运行。
// 这里提供它们需要的平台功能：内存、固件、日志、时间，以及一个专用的工作线程。
//
// 网卡只能访问一块 96 MiB 的内存，由系统的 SMMU 限制。它和处理器缓存保持一致，不需要清缓存。
//
// 启动参数 gts7l-wifi
//   0 或没有   关闭
//   1          启动网卡和它的固件，建立 en0（见 WifiInterface.cpp）
//   2          另外每 30 秒扫描一次，日志里只写找到的网络数量和信号强度
//   3          只启动网卡，不建立 en0
// gts7l-wifi-log=掩码  ath11k 的调试信息，各位的含义见它的 debug.h，例如 0x1064
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "../Common/Registers.h"
#include "../Gts7lGpu/GpuStreams.h"
#include "../Gts7lPcie/PcieDevice.h"
#include "ArmSmmu4KMmio.h"
#include "ArmSmmu4KProgram.h"
#include "WifiInterface.h"
#include "WifiMemory.h"
#include "WifiSystem.h"
#include "nw_abi.h"

#define LOG(format, ...) IOLog("Gts7lWifi: " format "\n", ##__VA_ARGS__)

extern "C" void read_random(void *buffer, unsigned bytes);
extern "C" void _disable_preemption(void);
extern "C" void _enable_preemption(void);
// Gts7lPlatform
extern "C" void gts7l_smmu_lock(void);
extern "C" void gts7l_smmu_unlock(void);
// 上游的 ArmCpu
extern "C" IOReturn armcpu_spi_attach(uint32_t interrupt, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);
extern "C" uint64_t armcpu_spi_count(uint32_t interrupt);

// 固件由 scripts/build-gts7l-wifi.py 从平板自己的分区备份里放进来，仓库里没有
#define FIRMWARE(name) extern "C" const uint8_t gts7l_wifi_##name##_start[], gts7l_wifi_##name##_end[]
extern "C" unsigned int ath11k_debug_mask;
FIRMWARE(amss); FIRMWARE(m3); FIRMWARE(board); FIRMWARE(regdb);

namespace {
struct File { const char *name; const uint8_t *start, *end; };
const File files[] = {
  {"amss.bin", gts7l_wifi_amss_start, gts7l_wifi_amss_end}, {"m3.bin", gts7l_wifi_m3_start, gts7l_wifi_m3_end},
  {"board.bin", gts7l_wifi_board_start, gts7l_wifi_board_end}, {"regdb.bin", gts7l_wifi_regdb_start, gts7l_wifi_regdb_end},
};

constexpr uint64_t smmuBase = 0x15000000, windowBus = 0xa0000000;
constexpr uint32_t smmuSize = 0x100000, windowBytes = 96u << 20, tableBytes = 0x40000, messagePage = 4096;
constexpr uint16_t stream = 0x1c01;                                    // 网卡；根端口（0x1c00）自己不访问内存
constexpr unsigned firstBank = 8, addressSpaceId = 0x1c;
constexpr uint32_t messageInterrupt = 32 + 141;                        // PCIe 控制器收到网卡的消息

IOBufferMemoryDescriptor *windowMemory, *tableMemory;
struct wifi_window window;
IOSimpleLock *windowLock;
unsigned mode;
uint32_t bankOffset;                                                   // 网卡用的映射表在 SMMU 里的位置

// ---- 网卡能访问的内存 ----

bool contiguous(IOBufferMemoryDescriptor **memory, uint32_t bytes, IOOptionBits cache, uint64_t *physical) {
  *memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) | cache, bytes, PAGE_SIZE);
  if (!*memory) return false;
  IOByteCount length = 0;
  *physical = (*memory)->getPhysicalSegment(0, &length);
  return *physical && length >= bytes;
}

// 登记一个编号，让它使用 bank 的映射表。整张表由平板的固件看管：有些空项写不进去，一项也不能同时匹配多个编号。写入后读回一致才算数
bool place(Registers &smmu, const uint32_t *smr, const uint32_t *s2cr, unsigned entries, uint16_t id, unsigned bank) {
  int tried = 0;
  for (int slot = static_cast<int>(entries) - 1; slot >= 0 && tried < 4; slot--) {
    if (smr[slot] & (GPU_SMR_VALID | 0x7fff)) continue;
    tried++;
    smmu.write(0xc00 + 4 * slot, gpu_s2cr(bank));
    smmu.write(0x800 + 4 * slot, gpu_smr(id, 0));
    const uint32_t match = smmu.read(0x800 + 4 * slot), target = smmu.read(0xc00 + 4 * slot);
    const bool placed = match == gpu_smr(id, 0) && (target & (GPU_S2CR_TYPE | 0xff)) == gpu_s2cr(bank);
    LOG("SMMU entry %d: stream %x -> bank %u %s, now %08x -> %08x", slot, id, bank, placed ? "accepted" : "refused", match, target);
    if (placed) return true;
    smmu.write(0x800 + 4 * slot, smr[slot]); smmu.write(0xc00 + 4 * slot, s2cr[slot]);
  }
  return false;
}

bool openStream(const ArmSmmu4KConfig *config, const ArmSmmu4KResult *tables) {
  Registers smmu;
  if (!smmu.adopt(mapPhysical(smmuBase, smmuSize, 0))) return false;
  const uint32_t id0 = smmu.read(0x20), id1 = smmu.read(0x24), id2 = smmu.read(0x28), entries = min(id0 & 0xff, 128), banks = id1 & 0xff;
  uint32_t smr[128], s2cr[128];
  for (unsigned i = 0; i < entries; i++) { smr[i] = smmu.read(0x800 + 4 * i); s2cr[i] = smmu.read(0xc00 + 4 * i); }
  const unsigned page = id1 >> 31 ? 0x10000 : 0x1000, contexts = page << ((id1 >> 28 & 7) + 1);
  bool ok = true;
  for (unsigned i = 0; i < entries; i++) if (gpu_smr_overlaps(smr[i], stream, 0)) ok = false;
  unsigned bank = firstBank;
  while (bank < banks && (gpu_bank_in_use(smr, s2cr, entries, bank, -1) || smmu.read(contexts + bank * page) & 1)) bank++;
  LOG("SMMU id %08x %08x %08x, bank %u of %u, streams %s", id0, id1, id2, bank, banks, ok ? "free" : "taken");
  ok = ok && bank < banks;
  bankOffset = contexts + bank * page;
  if (ok) {
    static ArmSmmu4KMmio mapping;
    static ArmSmmu4KIo io;
    mapping = {reinterpret_cast<volatile unsigned char *>(const_cast<uint32_t *>(smmu.base)), smmuSize};
    static ArmSmmu4KContextConfig context;
    context.lower = config; context.lower_tables = tables; context.id0 = id0; context.id2 = id2; context.asid = addressSpaceId;
    ArmSmmu4KProgramResult program = {};
    ArmSmmu4KStatus status = ArmSmmu4KBindMmio(&mapping, &io);
    if (status == ArmSmmu4KSuccess) status = ArmSmmu4KProgramDisabledContext(&io, bank, &context, 10000, &program);
    LOG("SMMU bank %u: status %d phase %u, sctlr %08x tcr %08x/%08x ttbr %llx mair %08x fault %08x", bank, status, program.phase, program.readback.sctlr,
        program.readback.tcr, program.readback.tcr2, program.readback.ttbr0, program.readback.mair0, program.fault_status);
    ok = status == ArmSmmu4KSuccess;
    ok = ok && place(smmu, smr, s2cr, entries, stream, bank);
  }
  smmu.release();
  return ok;
}

// 网卡经过 SMMU 访问内存，所以这块内存只需要在内核里连续。开机一段时间后很难再找到 96 MiB 物理上连续的内存
size_t describeWindow(ArmSmmu4KRange *ranges, size_t most) {
  size_t count = 0;
  for (IOByteCount at = 0, length = 0; at < windowBytes; at += length) {
    const uint64_t physical = windowMemory->getPhysicalSegment(at, &length, kIOMemoryMapperNone);
    if (!physical || !length || count == most) return 0;
    length = min(length, windowBytes - at);
    ranges[count++] = {windowBus + at, physical, length, ArmSmmu4KRead | ArmSmmu4KWrite, 1, 3};
  }
  return count;
}

bool openWindow() {
  static ArmSmmu4KConfig config;
  static ArmSmmu4KResult result;
  uint64_t tables = 0;
  constexpr size_t mostRanges = windowBytes / PAGE_SIZE;
  windowMemory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMapCopybackCache), windowBytes, PAGE_SIZE);
  auto *ranges = static_cast<ArmSmmu4KRange *>(IOMallocZeroData(mostRanges * sizeof(ArmSmmu4KRange)));
  const size_t count = windowMemory && ranges ? describeWindow(ranges, mostRanges) : 0;
  if (!count || !contiguous(&tableMemory, tableBytes, kIOMapWriteCombineCache, &tables)) {
    LOG("no memory for the radio");
    return false;
  }
  config = {32, 36, tables, windowBytes / 4096};
  auto *words = static_cast<uint64_t *>(tableMemory->getBytesNoCopy());
  for (uint32_t i = 0; i < tableBytes / 8; i++) const_cast<volatile uint64_t *>(words)[i] = 0;
  const ArmSmmu4KStatus status = ArmSmmu4KBuild(&config, ranges, count, words, tableBytes / 4096, &result);
  barrier();
  LOG("%u MiB in %zu pieces, tables status %d, %zu tables", windowBytes >> 20, count, status, result.table_pages);
  IOFreeData(ranges, mostRanges * sizeof(ArmSmmu4KRange));
  if (status != ArmSmmu4KSuccess) return false;
  gts7l_smmu_lock();
  const bool ok = openStream(&config, &result);
  gts7l_smmu_unlock();
  // 最后一页的地址留给中断消息
  window.base = static_cast<uint8_t *>(windowMemory->getBytesNoCopy());
  window.bus = windowBus;
  window.units = (windowBytes - messagePage) / WIFI_UNIT;
  const uint32_t mapBytes = (windowBytes / WIFI_UNIT + 63) / 64 * 8, lengthBytes = windowBytes / WIFI_UNIT * 4;
  window.taken = static_cast<uint64_t *>(IOMallocZeroData(mapBytes));
  window.lengths = static_cast<uint32_t *>(IOMallocZeroData(lengthBytes));
  windowLock = IOSimpleLockAlloc();
  return ok && window.taken && window.lengths && windowLock;
}

void logFaults() {
  Registers smmu;
  if (!smmu.adopt(mapPhysical(smmuBase, smmuSize))) return;
  LOG("SMMU bank fault %08x, address %08x%08x, syndrome %08x %08x", smmu.read(bankOffset + 0x58), smmu.read(bankOffset + 0x64), smmu.read(bankOffset + 0x60),
      smmu.read(bankOffset + 0x68), smmu.read(bankOffset + 0x6c));
  LOG("SMMU global fault %08x, address %08x%08x, syndrome %08x %08x", smmu.read(0x48), smmu.read(0x44), smmu.read(0x40), smmu.read(0x50), smmu.read(0x54));
  smmu.release();
}

// ---- 平台功能 ----

uint64_t nanoseconds() {
  uint64_t value;
  absolutetime_to_nanoseconds(mach_absolute_time(), &value);
  return value;
}
uint64_t bootNanoseconds() {
  uint64_t value;
  absolutetime_to_nanoseconds(mach_continuous_time(), &value);
  return value;
}
uint64_t milliseconds() { return nanoseconds() / 1000000; }
void rest(unsigned ms) { IOSleep(ms); }
void delay(unsigned us) { IODelay(us); }
void report(int level, const char *line) { if (level < 7) LOG("%s%s", level < 4 ? "error: " : level == 4 ? "warning: " : "", line); }

// 适配层认定状态已经不可信。让这个线程永远停下，系统的其余部分继续运行
void halt() {
  LOG("the driver gave up");
  logFaults();
  for (;;) IOSleep(1000000);
}

// 前 16 字节记下长度
void *allocate(size_t bytes) {
  auto *memory = static_cast<uint64_t *>(IOMallocData(bytes + 16));
  if (!memory) return nullptr;
  memory[0] = bytes + 16;
  return memory + 2;
}
void release(void *pointer) {
  if (auto *memory = static_cast<uint64_t *>(pointer)) IOFreeData(memory - 2, memory[-2]);
}

void *takeShared(size_t bytes, uint64_t *bus) {
  const IOInterruptState state = IOSimpleLockLockDisableInterrupt(windowLock);
  const int64_t unit = wifi_window_take(&window, bytes);
  IOSimpleLockUnlockEnableInterrupt(windowLock, state);
  if (unit < 0) { LOG("no shared memory for %zu bytes, %u KiB in use", bytes, window.used); return nullptr; }
  uint8_t *address = window.base + unit * WIFI_UNIT;
  bzero(address, bytes);
  *bus = wifi_window_bus(&window, address, bytes);
  return address;
}
void giveShared(size_t, void *address, uint64_t) {
  const IOInterruptState state = IOSimpleLockLockDisableInterrupt(windowLock);
  const int known = wifi_window_give(&window, address);
  IOSimpleLockUnlockEnableInterrupt(windowLock, state);
  if (!known) LOG("released unknown shared memory");
}
uint64_t busAddress(void *address, size_t bytes, int) {
  barrier();
  return wifi_window_bus(&window, address, bytes);
}
void synchronize(uint64_t, size_t, int) { barrier(); }

int firmware(const char *path, const uint8_t **data, size_t *size) {
  const char *name = path;
  for (const char *c = path; *c; c++) if (*c == '/') name = c + 1;
  for (const File &file : files) {
    if (strcmp(file.name, name) || file.end == file.start) continue;
    *data = file.start; *size = static_cast<size_t>(file.end - file.start);
    return 0;
  }
  LOG("firmware %s is not available", name);
  return -1;
}

// 控制器收下网卡的消息后发出中断，直到取走为止。中断里只取走编号，处理交给工作线程
uint32_t arrived;
bool interrupts;
void messageArrived(void *) {
  __atomic_fetch_or(&arrived, pcie::takeMessages(), __ATOMIC_RELEASE);
  gts7l_wifi_wake();
}

void gatherEvents() {
  if (const uint32_t messages = pcie::takeMessages() | __atomic_exchange_n(&arrived, 0, __ATOMIC_ACQ_REL)) nw_wifi_irq_pending(messages);
  nw_wifi_poll();
}

unsigned place(int offset) { return offset < 0 ? pcie::capability(0x10) + (static_cast<unsigned>(offset) & 0xfff) : static_cast<unsigned>(offset); }
int readConfiguration(int offset, int size, uint32_t *value) { *value = pcie::read(place(offset), static_cast<unsigned>(size)); return 0; }
int writeConfiguration(int offset, int size, uint32_t value) { pcie::write(place(offset), static_cast<unsigned>(size), value); return 0; }
int messageTarget(uint32_t *low, uint32_t *high, uint32_t *data) {
  *low = static_cast<uint32_t>(windowBus) + windowBytes - messagePage; *high = 0; *data = 0;
  pcie::openMessages(*low);
  if (!interrupts) {
    const IOReturn result = armcpu_spi_attach(messageInterrupt, false, messageArrived, nullptr, nullptr, nullptr);
    interrupts = result == kIOReturnSuccess;
    if (!interrupts) LOG("interrupt %u: error %x, asking every 2 ms instead", messageInterrupt, result);
  }
  return 0;
}

const struct lx_platform platform = {
  .now_ms = milliseconds, .sleep_ms = rest, .poll = gatherEvents, .log = report, .halt = halt, .alloc = allocate, .free = release,
  .dma_alloc = takeShared, .dma_free = giveShared, .dma_map = busAddress, .dma_sync = synchronize, .fw_get = firmware,
  .now_ns = nanoseconds, .boottime_ns = bootNanoseconds, .busy_delay_us = delay,
  .preempt_disable = _disable_preemption, .preempt_enable = _enable_preemption,
};
struct nw_board board;

// ---- 工作线程 ----

int awake;
void pause(unsigned ms) {
  assert_wait_timeout(&awake, THREAD_UNINT, ms, NSEC_PER_MSEC);
  if (__atomic_exchange_n(&awake, 0, __ATOMIC_ACQ_REL)) clear_wait(current_thread(), THREAD_AWAKENED);
  thread_block(THREAD_CONTINUE_NULL);
}

void (*scanEnded)(void);
void scanned() {
  int strongest = -200;
  const int count = nw_wifi_bss_count();
  for (int i = 0; i < count; i++) {
    static struct nw_bss_info network;
    if (!nw_wifi_bss_get(i, &network) && network.signal_dbm > strongest) strongest = network.signal_dbm;
  }
  LOG("scan finished: %d networks, strongest %d dBm", count, count ? strongest : 0);
  if (scanEnded) scanEnded();
}

[[noreturn]] void work() {
  board.device_id = static_cast<uint16_t>(pcie::read(2, 2));
  board.msi_cap = static_cast<uint16_t>(pcie::capability(5));
  board.irq_base = 1;
  board.cfg_read = readConfiguration; board.cfg_write = writeConfiguration; board.msi_target = messageTarget;
  uint32_t size = 0;
  board.bar = const_cast<uint8_t *>(pcie::window(&size));
  board.bar_len = size;
  LOG("device %04x, message capability at %x", board.device_id, board.msi_cap);
  pcie::write(4, 2, pcie::read(4, 2) | 6);
  nw_wifi_set_platform(&platform);
  static struct nw_wifi_events events;
  wifi::handlers(&events);
  scanEnded = events.scan_done;
  events.scan_done = scanned;
  nw_wifi_set_events(&events);
  nw_wifi_irq_mode(1);
  const int result = nw_wifi_start(&platform, &board);
  LOG("start: %d, stage %u", result, nw_wifi_stats.stage);
  uint64_t nextScan = 0, nextReport = 0, rounds = 0;
  constexpr uint32_t ready = 4;
  uint32_t stage = 0;
  for (;; rounds++) {
    gatherEvents();
    if (nw_wifi_step()) continue;
    const uint64_t now = milliseconds();
    if (nw_wifi_stats.stage != stage) {
      stage = nw_wifi_stats.stage;
      LOG("stage %u%s", stage, stage == ready ? ", the radio is ready" : "");
      if (stage == ready) {
        struct nw_wifi_status status;
        nw_wifi_status_get(&status);
        nw_wifi_power(1);
        if (mode != 3) wifi::publish(status.mac);
      }
    }
    if (now >= nextReport) {
      nextReport = now + 20000;
      LOG("stage %u, %u scans, %u networks, %u frames, error %d, shared memory %u KiB (most %u), %llu interrupts, %llu rounds", stage, nw_wifi_stats.scans,
          nw_wifi_stats.bss_seen, nw_wifi_stats.frames, nw_wifi_stats.last_err, window.used, window.most, armcpu_spi_count(messageInterrupt), rounds);
      if (stage < ready) { pcie::logErrors(); logFaults(); }
    }
    if (mode == 2 && stage == ready && now >= nextScan) {
      nextScan = now + 30000;
      LOG("scan requested: %d", nw_wifi_scan(nullptr, 0));
    }
    // 有中断时，别的线程的请求和网卡的消息都会叫醒这里，只是以防万一才定期醒来
    const unsigned wait = nw_wifi_wait_ms(armcpu_spi_count(messageInterrupt) ? 100 : 2);
    if (wait) pause(wait);
  }
}

// 内核线程的栈是 16 KiB。Linux 的代码在等待时会继续处理别的事情，一层套一层，需要更大的栈
extern "C" void gts7l_wifi_enter(void) { work(); }

void run(void *, wait_result_t) {
  constexpr size_t stackBytes = 256 * 1024;
  if (!pcie::connect() || !openWindow()) return LOG("not started");
  pcie::openStreams();
  auto *stack = static_cast<uint8_t *>(IOMallocZeroData(stackBytes));
  if (!stack) return LOG("no memory for the stack");
  void *top = stack + stackBytes - 64;
  __asm__ volatile("mov x29, sp\n mov sp, %0\n stp x29, x30, [sp, #-16]!\n mov x29, sp\n bl _gts7l_wifi_enter\n brk #1" : : "r"(top) : "memory");
}
}  // namespace

// 网卡的存储器里没有地址时使用。第一个字节的第二位表示这是自己指定的地址
extern "C" int gts7l_wifi_address(uint8_t *address) {
  static uint8_t chosen[6];
  if (!chosen[0]) { read_random(chosen, sizeof(chosen)); chosen[0] = static_cast<uint8_t>((chosen[0] & 0xfc) | 2); }
  memcpy(address, chosen, sizeof(chosen));
  return 0;
}

extern "C" void gts7l_wifi_wake(void) {
  __atomic_store_n(&awake, 1, __ATOMIC_RELEASE);
  thread_wakeup(&awake);
}

// 由 Gts7lPlatform 在 bsd_init 里调用
extern "C" void gts7l_wifi_start(void) {
  if (!PE_parse_boot_argn("gts7l-wifi", &mode, sizeof(mode)) || !mode) return;
  PE_parse_boot_argn("gts7l-wifi-log", &ath11k_debug_mask, sizeof(ath11k_debug_mask));
  char only[33] = "";
  if (PE_parse_boot_argn("gts7l-wifi-only", only, sizeof(only))) wifi_system_only(only);
  thread_t thread;
  if (kernel_thread_start(run, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
