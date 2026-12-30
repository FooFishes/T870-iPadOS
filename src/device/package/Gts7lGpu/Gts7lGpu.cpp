// SPDX-License-Identifier: MIT
// SM-T870 的 Adreno 650：供电、GMU（GPU 自带的电源管理处理器）和 GPU 的 SMMU。
//
// 寄存器顺序的主体来自上游组件：SM8250 的 kits/Sm8250Platform（A650Gmu、A650GmuPower）和 kits/AdrenoFirmware、
// kits/ArmSmmu4K。这里负责本机的部分：映射寄存器、准备内存、GPU SMMU 的上下文，按顺序调用并记录每一步。
//
// 启动参数 gts7l-gpu，数字越大走得越远：
//   0 或没有   不接触硬件
//   1          只读时钟和供电状态，读 AOP 的命令数据库
//   2          另外打开配置总线的时钟
//   3          另外给 CX 供电，记录 GPU SMMU 的状态
//   4          另外打开 GMU 的时钟
//   5          另外建立 GMU 的地址映射，加载固件，走完启动时的消息
//   6          另外由 GMU 给 GX（图形核心）供电，读 GPU 的状态
//   7          另外设置图形核心，启动命令处理器（CP），执行它的初始化命令
//   8          另外由安全世界启动 a650_zap，让 GPU 离开安全模式，并让它往内存里写一个数
//   9          另外登记 NativeAdrenoGpu 服务，供系统里的程序使用
//   10         另外登记 AGXAccelerator，iPadOS 的 Metal 会按它加载插件
//
// 每一步开始前先写一行日志。寄存器访问出错会使内核停止，最后一行日志就是停下的位置。
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "../Common/Registers.h"
#include "A650Gmu.h"
#include "A650GmuPower.h"
#include "ArmSmmu4KMmio.h"
#include "ArmSmmu4KProgram.h"
#include "GpuCore.h"
#include "GpuService.h"
#include "GpuSpeed.h"
#include "GpuStreams.h"
#include "SecureFirmware.h"

#define LOG(format, ...) IOLog("Gts7lGpu: " format "\n", ##__VA_ARGS__)

// 固件由 scripts/build-gts7l-gpu.py 从平板自己的分区备份里放进来，仓库里没有
extern "C" const uint8_t gts7l_gpu_gmu_start[], gts7l_gpu_gmu_end[], gts7l_gpu_sqe_start[], gts7l_gpu_sqe_end[], gts7l_gpu_zap_start[],
  gts7l_gpu_zap_end[], gts7l_gpu_zap_segment_start[], gts7l_gpu_zap_segment_end[];

namespace {
struct Range { uint64_t address; uint32_t size; };
constexpr Range powerRanges[A650GpuWindows] = {
  {A650_GPU_BASE_GCC_GPU, 0x1000}, {A650_GPU_BASE_GCC_VOTE, 0x1000}, {A650_GPU_BASE_GPUCC, 0x9000}, {A650_GPU_BASE_SMMU_GR0, 0x10000},
  {A650_GPU_BASE_GPU, 0x40000}, {A650_GPU_BASE_GMU, A650_GMU_CORE_BYTES}, {A650_GPU_BASE_RSCC, A650_GMU_RSCC_BYTES},
};
constexpr uint64_t pdcAddress = 0xb290000;
Registers windows[A650GpuWindows], pdc;

// GPU 自己的 SMMU 里的一个地址空间，这里只给 GMU 用。stream 来自设备树 qcom,gmu 的 iommus。
// 0 号上下文留给图形核心（GpuService.cpp），固件按这个约定切换页表
struct Space {
  const char *name;
  unsigned bank, asid;
  uint16_t stream, mask;
  ArmSmmu4KConfig table;
  ArmSmmu4KResult result;
  ArmSmmu4KContextConfig context;
};
Space gmuSpace = {"GMU", 1, 1, 5, 0x400, {}, {}, {}};

// ---- 上游组件需要的回调 ----

int powerRead(void *, unsigned window, size_t offset, uint32_t *value) {
  if (window >= A650GpuWindows || !windows[window].base || offset + 4 > powerRanges[window].size) return -1;
  *value = windows[window].read(static_cast<unsigned>(offset));
  return 0;
}
int powerWrite(void *, unsigned window, size_t offset, uint32_t value) {
  if (window >= A650GpuWindows || !windows[window].base || offset + 4 > powerRanges[window].size) return -1;
  windows[window].write(static_cast<unsigned>(offset), value);
  return 0;
}
int orderAccesses(void *) { barrier(); return 0; }
void delay(void *, unsigned microseconds) { IODelay(microseconds); }

const Registers *gmuWindow(unsigned window) {
  return window == A650GmuCore ? &windows[A650GpuWinGmu] : window == A650GmuRscc ? &windows[A650GpuWinRscc] : window == A650GmuPdc ? &pdc : nullptr;
}
int gmuRead(void *, unsigned window, size_t offset, uint32_t *value) {
  const Registers *r = gmuWindow(window);
  if (!r || !r->base) return -1;
  *value = r->read(static_cast<unsigned>(offset));
  return 0;
}
int gmuWrite(void *, unsigned window, size_t offset, uint32_t value) {
  const Registers *r = gmuWindow(window);
  if (!r || !r->base) return -1;
  r->write(static_cast<unsigned>(offset), value);
  return 0;
}
int nowMicroseconds(void *, uint64_t *value) {
  uint64_t nanoseconds;
  absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
  *value = nanoseconds / 1000;
  return 0;
}
int waitMicroseconds(void *, unsigned microseconds) { IODelay(microseconds); return 0; }

// ---- 命令数据库 ----

// 供电档位表和总线地址由 AOP 写在一块保留内存里。整块复制出来再解析，解析结果指向这份副本
uint8_t *database;
A650GpuDbResult resources;

bool readDatabase() {
  Registers source;
  if (!source.adopt(mapPhysical(A650_CMD_DB_BASE, A650_CMD_DB_BYTES))) { LOG("cannot map the command database"); return false; }
  database = static_cast<uint8_t *>(IOMallocData(A650_CMD_DB_BYTES));
  for (unsigned at = 0; database && at < A650_CMD_DB_BYTES; at += 4) *reinterpret_cast<uint32_t *>(database + at) = source.read(at);
  source.release();
  if (!database) return false;
  A650GpuDbStatus status = A650GpuCommandDbParse(database, A650_CMD_DB_BYTES, &resources);
  if (status != A650GpuDbSuccess) {
    LOG("command database: status %d, header %08x %08x", status, A650GpuLe32(database), A650GpuLe32(database + 4));
    return false;
  }
  LOG("command database: gfx %zu mx %zu cx %zu bytes, SH0 %x MC0 %x ACV %x CN0 %x", resources.gfx_bytes, resources.mx_bytes,
      resources.cx_bytes, resources.sh0, resources.mc0, resources.acv, resources.cn0);
  return true;
}

// ---- GPU 的 SMMU ----

const Registers &smmu() { return windows[A650GpuWinSmmu]; }

void logStreams(uint32_t id0, uint32_t id1) {
  unsigned count = id0 & 0xff, banks = id1 & 0xff, page = id1 >> 31 ? 0x10000 : 0x1000, first = page << ((id1 >> 28 & 7) + 1);
  LOG("SMMU scr0 %08x acr %08x id0 %08x id1 %08x id2 %08x id7 %08x, %u entries, %u banks from %x", smmu().read(0), smmu().read(0x10), id0, id1,
      smmu().read(0x28), smmu().read(0x3c), count, banks, first);
  for (unsigned i = 0; i < count && i < 128; i++) {
    uint32_t smr = smmu().read(0x800 + 4 * i), s2cr = smmu().read(0xc00 + 4 * i);
    if (smr >> 31 || i == 0) LOG("SMMU entry %u: %08x -> %08x", i, smr, s2cr);
  }
  for (unsigned i = 0; i < banks && first + (i + 1) * page <= 0x10000; i++)
    LOG("SMMU bank %u: cbar %08x sctlr %08x actlr %08x tcr %08x ttbr %08x%08x fsr %08x", i, smmu().read(page + 4 * i), smmu().read(first + i * page),
        smmu().read(first + i * page + 4), smmu().read(first + i * page + 0x30), smmu().read(first + i * page + 0x24),
        smmu().read(first + i * page + 0x20), smmu().read(first + i * page + 0x58));
}

// CX 刚通电时 SMMU 可能还在复位状态：所有请求不经转换直接通过。改成没有登记的请求一律拒绝，
// 顺序同 Linux 的 arm_smmu_device_reset。转换缓存的内容在通电后是随机的，总要清空
bool initializeSmmu(uint32_t id0, uint32_t id1) {
  uint32_t scr0 = smmu().read(0);
  unsigned count = id0 & 0xff, banks = id1 & 0xff, page = id1 >> 31 ? 0x10000 : 0x1000, first = page << ((id1 >> 28 & 7) + 1);
  if (scr0 & 1) {
    // 还没有启用过，里面的内容没有意义
    for (unsigned i = 0; i < count && i < 128; i++) { smmu().write(0x800 + 4 * i, 0); smmu().write(0xc00 + 4 * i, GPU_S2CR_FAULT); }
    for (unsigned i = 0; i < banks && first + (i + 1) * page <= 0x10000; i++) { smmu().write(first + i * page, 0); smmu().write(first + i * page + 0x58, ~0u); }
  }
  smmu().write(0x48, smmu().read(0x48));
  smmu().write(0x6c, 0);  // TLBIALLH
  smmu().write(0x68, 0);  // TLBIALLNSNH
  smmu().write(0x70, 0);  // sTLBGSYNC
  unsigned waited = 0;
  while ((smmu().read(0x74) & 1) && waited++ < 1000) IODelay(10);
  if (!(scr0 & 1) && (scr0 & 1u << 10)) {
    LOG("SMMU already set up, sync %s", waited < 1000 ? "done" : "TIMED OUT");
    return waited < 1000;
  }
  // 出错时返回错误，未登记的拒绝，不广播，允许各上下文单独失效
  uint32_t wanted = (scr0 & ~(1u | 1u << 13 | 3u << 14 | 1u << 2 | 1u << 5)) | 1u << 1 | 1u << 4 | 1u << 10 | 1u << 11 | 1u << 12;
  smmu().write(0, wanted);
  uint32_t actual = smmu().read(0);
  LOG("SMMU scr0 %08x -> %08x, sync %s", scr0, actual, waited < 1000 ? "done" : "TIMED OUT");
  return !(actual & 1) && (actual & 1u << 10) && waited < 1000;
}

// ---- 给 GMU 和图形核心的内存 ----

// 一整块物理上连续的内存。GPU 不与 CPU 缓存保持一致，所以两边都不缓存
struct Block {
  IOBufferMemoryDescriptor *memory;
  uint8_t *base;
  uint64_t physical;
  volatile uint32_t *words(uint32_t offset) const { return reinterpret_cast<volatile uint32_t *>(base + offset); }
  bool allocate(uint32_t bytes) {
    memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
      static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits>(kIOMapWriteCombineCache), bytes, PAGE_SIZE);
    if (!memory) return false;
    IOByteCount length = 0;
    physical = memory->getPhysicalSegment(0, &length);
    base = static_cast<uint8_t *>(memory->getBytesNoCopy());
    if (!physical || length < bytes) return false;
    for (uint32_t at = 0; at < bytes; at += 4) *words(at) = 0;
    barrier();
    return true;
  }
};

// 内存里的一段，iova 是 GMU 或 GPU 看到的地址
struct Piece { uint64_t iova; uint32_t bytes, offset; unsigned permissions; };
constexpr unsigned gmuCode = ArmSmmu4KRead | ArmSmmu4KWrite | ArmSmmu4KPrivileged | ArmSmmu4KExecute;

// GMU：代码从 0x4000 开始，数据从 0x60000000 开始（Linux 的 a6xx_gmu.c）
enum { Code, Dummy, Log, Messages, Debug, GmuPieces };
constexpr uint32_t codeBytes = 0x1fc000, gmuTables = codeBytes + 0x14000, gmuTableBytes = 0x10000;
constexpr Piece gmuPieces[GmuPieces] = {
  {0x4000, codeBytes, 0, gmuCode},
  {0x60000000, 0x4000, codeBytes, ArmSmmu4KRead | ArmSmmu4KWrite},
  {0x60004000, 0x4000, codeBytes + 0x4000, ArmSmmu4KRead | ArmSmmu4KWrite},
  {0x60008000, 0x4000, codeBytes + 0x8000, ArmSmmu4KRead | ArmSmmu4KWrite},
  {0x60400000, 0x8000, codeBytes + 0xc000, ArmSmmu4KRead | ArmSmmu4KWrite},
};
Block gmuMemory;

ArmSmmu4KMmio smmuMapping;
ArmSmmu4KIo smmuIo;

// 为 space 建立页表，设置它的上下文，最后放行它的 stream
bool attach(Space &space, const Block &block, const Piece *pieces, unsigned count, uint32_t tables, uint32_t tableBytes, unsigned inputBits, uint32_t id0) {
  ArmSmmu4KRange ranges[8];
  if (count > 8) return false;
  size_t pages = 0;
  for (unsigned i = 0; i < count; i++) {
    ranges[i] = {pieces[i].iova, block.physical + pieces[i].offset, pieces[i].bytes, pieces[i].permissions, 0, 2};
    pages += pieces[i].bytes / 4096;
  }
  space.table = {inputBits, 36, block.physical + tables, pages};
  ArmSmmu4KStatus status = ArmSmmu4KBuild(&space.table, ranges, count, reinterpret_cast<uint64_t *>(block.base + tables), tableBytes / 4096, &space.result);
  barrier();
  LOG("%s memory at %llx, tables status %d, %zu tables, %zu pages", space.name, block.physical, status, space.result.table_pages, space.result.leaf_pages);
  if (status != ArmSmmu4KSuccess) return false;

  unsigned entries = id0 & 0xff;
  uint32_t smr[128], s2cr[128];
  if (entries > 128) entries = 128;
  for (unsigned i = 0; i < entries; i++) { smr[i] = smmu().read(0x800 + 4 * i); s2cr[i] = smmu().read(0xc00 + 4 * i); }
  int slot = gpu_stream_slot(smr, entries, space.stream, space.mask);
  if (slot < 0 || gpu_bank_in_use(smr, s2cr, entries, space.bank, slot)) { LOG("SMMU slot %d, bank %u is not free", slot, space.bank); return false; }
  // 先让这个 stream 被拒绝，再设置上下文，最后才放行
  smmu().write(0xc00 + 4 * slot, GPU_S2CR_FAULT);

  smmuMapping = {reinterpret_cast<volatile unsigned char *>(const_cast<uint32_t *>(smmu().base)), 0x10000};
  if (ArmSmmu4KBindMmio(&smmuMapping, &smmuIo) != ArmSmmu4KSuccess) return false;
  space.context = {};
  space.context.lower = &space.table;
  space.context.lower_tables = &space.result;
  space.context.id0 = id0;
  space.context.id2 = smmu().read(0x28);
  space.context.asid = space.asid;
  ArmSmmu4KProgramResult program = {};
  status = ArmSmmu4KProgramDisabledContext(&smmuIo, space.bank, &space.context, 10000, &program);
  LOG("SMMU bank %u: status %d phase %u, sctlr %08x tcr %08x/%08x ttbr %llx mair %08x fault %08x", space.bank, status, program.phase, program.readback.sctlr,
      program.readback.tcr, program.readback.tcr2, program.readback.ttbr0, program.readback.mair0, program.fault_status);
  if (status != ArmSmmu4KSuccess) return false;
  smmu().write(0x800 + 4 * slot, gpu_smr(space.stream, space.mask));
  smmu().write(0xc00 + 4 * slot, gpu_s2cr(space.bank));
  uint32_t smrNow = smmu().read(0x800 + 4 * slot), s2crNow = smmu().read(0xc00 + 4 * slot);
  LOG("SMMU entry %d now %08x -> %08x", slot, smrNow, s2crNow);
  return smrNow == gpu_smr(space.stream, space.mask) && (s2crNow & (GPU_S2CR_TYPE | 0xff)) == gpu_s2cr(space.bank);
}

// 出错时说明是哪一个地址没有映射
void logFault(const Space &space, uint32_t id1) {
  unsigned page = id1 >> 31 ? 0x10000 : 0x1000, bank = (page << ((id1 >> 28 & 7) + 1)) + space.bank * page;
  LOG("SMMU global fault %08x syndrome %08x %08x, %s fault %08x address %08x%08x syndrome %08x", smmu().read(0x48), smmu().read(0x50), smmu().read(0x54),
      space.name, smmu().read(bank + 0x58), smmu().read(bank + 0x64), smmu().read(bank + 0x60), smmu().read(bank + 0x68));
}

// ---- GMU ----

A650GmuDevice gmu;
AdrenoHfiStartupConfig startup;

bool startGmu(uint32_t id1) {
  size_t size = static_cast<size_t>(gts7l_gpu_gmu_end - gts7l_gpu_gmu_start);
  if (size < 16) { LOG("the image has no GMU firmware"); return false; }
  A650GmuDdrVote = 1;   // 由 GMU 为 GPU 请求内存带宽，这个内核没有别的地方会请求
  AdrenoHfiStartupStatus tables = A650GmuBuildStartup(resources.gfx, resources.gfx_bytes, resources.mx, resources.mx_bytes, resources.cx,
                                                      resources.cx_bytes, resources.mc0, resources.sh0, resources.acv, resources.cn0, &startup);
  if (tables != AdrenoHfiStartupSuccess) { LOG("performance tables: status %d", tables); return false; }
  gmu.io = {nullptr, {A650_GMU_CORE_BYTES, A650_GMU_RSCC_BYTES, A650_GMU_PDC_BYTES}, gmuRead, gmuWrite, orderAccesses};
  gmu.services = {nullptr, nowMicroseconds, waitMicroseconds};
  auto piece = [](unsigned i) -> A650GmuMemory {
    return {gmuMemory.words(gmuPieces[i].offset), gmuPieces[i].bytes, gmuPieces[i].iova};
  };
  A650GmuConfig config = {A650_GMU_CHIP_ID, gts7l_gpu_gmu_start, size, piece(Code), piece(Dummy), piece(Log), piece(Messages), 200};
  A650GmuStartupLimits limits = {2000, 100, 200000, 2000000};
  A650GmuStartupResult r;
  A650GmuStatus status = A650GmuColdStart(&gmu, &config, &startup, &limits, &r);
  LOG("GMU start: status %d phase %u, %u blocks, rsc stop %u ack %08x, firmware %08x init %08x hfi %08x, faults %08x %08x", status, r.load.phase,
      r.load.blocks, r.load.rsc_stop_status, r.load.rscc_ack, r.load.firmware_version, r.load.firmware_init_result, r.load.hfi_status,
      r.load.ao_fault_status, r.load.cm3_fault_status);
  LOG("GMU messages: status %d stage %d, transport %d error %x, %u sent, acknowledged %x, %llu us", r.protocol_status, r.protocol.stage,
      r.protocol.transport_status, r.protocol.firmware_error, r.protocol.published_commands, r.protocol.acknowledged_stages, r.protocol.elapsed_us);
  if (status != A650GmuSuccess) logFault(gmuSpace, id1);
  return status == A650GmuSuccess;
}

// GMU 寄存器区里的几个寄存器（a6xx_gmu.xml），从 0x3d6a000 算起
enum { GmuReset = 0x14000, GmuPowerState = 0x143b0, GmuInterrupts = 0x24c14, GmuSequencerRequest = 0x24c1c };
constexpr unsigned sequencerStatus = 0x10;  // RSCC 区的 RSC_STATUS0_DRV0
bool gmuRunning, coreRunning;

// 停下 GMU 并撤销它的供电请求，顺序同 Linux 的 a6xx_bus_clear_pending_transactions、a6xx_gmu_force_off 和 a6xx_rpmh_stop
void stopGmu() {
  const Registers &core = windows[A650GpuWinGmu];
  unsigned stopped = 0;
  int halted = coreRunning ? static_cast<int>(gpu_service_halt()) : -1;
  core.write(GmuReset, 1);
  core.write(GmuSequencerRequest, 1);
  while (stopped < 1000 && !(windows[A650GpuWinRscc].read(sequencerStatus) & 1u << 16)) { IODelay(10); stopped++; }
  core.write(GmuSequencerRequest, 0);
  coreRunning = gmuRunning = false;
  LOG("stopped: bus halt %d, GMU reset %x, sequencer %08x after %u us", halted, core.read(GmuReset), windows[A650GpuWinRscc].read(sequencerStatus), stopped * 10);
}

// ---- 图形核心 ----

uint32_t coreRead(uint32_t reg) { return windows[A650GpuWinGpu].read(4 * reg); }

// 调用安全世界。x0 返回 1 表示中途被打断，要带着 x6 继续；-12 表示正忙
int secureCall(uint32_t function, uint32_t types, uint64_t a, uint64_t b, uint64_t c, uint64_t *value) {
  for (unsigned attempt = 0;; attempt++) {
    register uint64_t x0 __asm__("x0") = function;
    register uint64_t x1 __asm__("x1") = types;
    register uint64_t x2 __asm__("x2") = a;
    register uint64_t x3 __asm__("x3") = b;
    register uint64_t x4 __asm__("x4") = c;
    register uint64_t x5 __asm__("x5") = 0;
    register uint64_t x6 __asm__("x6") = 0;
    register uint64_t x7 __asm__("x7") = 0;
    do {
      x1 = types; x2 = a; x3 = b; x4 = c; x5 = 0; x7 = 0;
      __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7) : :
                       "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory", "cc");
    } while (x0 == 1);
    int status = static_cast<int>(x0);
    *value = x1;
    if (status != -12 || attempt == 20) return status;
    IOSleep(30);
  }
}

constexpr unsigned zapId = 13;                                // 高通给 GPU 固件的编号
constexpr uint64_t zapRegion = 0x9031a000; constexpr uint32_t zapRegionBytes = 0x2000;  // 设备树 pil_gpu_region

// GPU 复位后处于安全模式，普通内存写不进去。a650_zap 由安全世界核对签名并启动，之后 CP 才能退出安全模式
bool startZap() {
  size_t mdt = static_cast<size_t>(gts7l_gpu_zap_end - gts7l_gpu_zap_start), segment = static_cast<size_t>(gts7l_gpu_zap_segment_end - gts7l_gpu_zap_segment_start);
  secure_image image;
  if (!secure_image_plan(gts7l_gpu_zap_start, mdt, segment, zapRegionBytes, &image)) { LOG("no usable zap firmware (%zu and %zu bytes)", mdt, segment); return false; }
  uint64_t value = 0;
  // 只作记录：本机的安全世界对 GPU 固件回答“不支持”，但仍然能加载；Linux 的 GPU 驱动也不问
  int status = secureCall(secure_pas_function(SECURE_PAS_IS_SUPPORTED), secure_arguments(1, 0), zapId, 0, 0, &value);
  uint64_t provided[3] = {};
  const uint32_t needed[3] = {SECURE_PAS_INIT_IMAGE, SECURE_PAS_MEM_SETUP, SECURE_PAS_AUTH_AND_RESET};
  int answers[3];
  for (unsigned i = 0; i < 3; i++) answers[i] = secureCall(secure_info_function, secure_arguments(1, 0), secure_call_name(secure_pas_function(needed[i])), 0, 0, &provided[i]);
  LOG("zap: supported %d/%llx, calls %d/%llx %d/%llx %d/%llx", status, value, answers[0], provided[0], answers[1], provided[1], answers[2], provided[2]);
  // 签名放在一块普通内存里，安全世界用完就不再需要
  Block metadata = {};
  Registers region;
  bool ok = metadata.allocate(static_cast<uint32_t>((mdt + PAGE_SIZE - 1) & ~static_cast<size_t>(PAGE_SIZE - 1))) && region.adopt(mapPhysical(zapRegion, zapRegionBytes, 0));
  if (ok) {
    memcpy(metadata.base, gts7l_gpu_zap_start, mdt);
    barrier();
    status = secureCall(secure_pas_function(SECURE_PAS_INIT_IMAGE), secure_arguments(2, 1), zapId, metadata.physical, 0, &value);
    LOG("zap: metadata %d/%llx", status, value);
    ok = !status && !value;
  } else LOG("zap: no memory");
  if (ok) {
    status = secureCall(secure_pas_function(SECURE_PAS_MEM_SETUP), secure_arguments(3, 0), zapId, zapRegion, image.reserved, &value);
    LOG("zap: region %d/%llx", status, value);
    ok = !status && !value;
  }
  if (ok) {
    for (uint32_t at = 0; at < image.reserved; at += 4) {
      uint32_t word = 0;
      if (at < image.bytes) memcpy(&word, gts7l_gpu_zap_segment_start + at, image.bytes - at < 4 ? image.bytes - at : 4);
      region.base[(image.offset + at) / 4] = word;
    }
    barrier();
    // 读回来核对：这块内存要是写不进去，安全世界会报错，但不说原因
    unsigned wrong = 0;
    for (uint32_t at = 0; at + 4 <= image.bytes; at += 4) {
      uint32_t word;
      memcpy(&word, gts7l_gpu_zap_segment_start + at, 4);
      if (region.base[(image.offset + at) / 4] != word) wrong++;
    }
    LOG("zap: %u bytes at %x of %x, %u words differ", image.bytes, image.offset, image.reserved, wrong);
    status = secureCall(secure_pas_function(SECURE_PAS_AUTH_AND_RESET), secure_arguments(1, 0), zapId, 0, 0, &value);
    LOG("zap: started %d/%llx", status, value);
    ok = !status && !value;
  }
  region.release();
  OSSafeReleaseNULL(metadata.memory);
  return ok;
}

// ---- 各步 ----

unsigned level;

// 温度过高时降低频率。请求和启动时的一样，由 GMU 按正确的顺序改变频率和电压，GPU 不用停下来。
// GMU 的消息队列在启动以后只有 watch 所在的线程使用，所以别的线程只记下要降几档，由它发送
volatile int wantedReduction, testReduction;   // 温控要求的；启动参数要求的，只在测试时有，一分钟后恢复
gpu_speed speed;                               // 只由 watch 所在的线程使用
volatile bool speedFixed;                      // 图形核心没有启动，或者 GMU 停了：频率不能再改变
uint64_t speedTrusted;                         // 到什么时候为止，可以认为降档已经生效。单位毫秒，和 milliseconds 一样

// 档位 1 到 7 对应 305、400、441.6、490、525、587、670 MHz。本机芯片（Adreno650v3）的原厂驱动也用到 670
unsigned fullSpeed() {
  unsigned most = 7;
  PE_parse_boot_argn("gts7l-gpu-speed", &most, sizeof(most));
  return most < 1 || most > 7 ? 1 : most;
}

int waitForAnswer(void *) { IOSleep(1); return 0; }
unsigned measureClock() { return coreRunning ? gpu_service_clock() : 0; }
uint64_t milliseconds() {
  uint64_t nanoseconds;
  absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
  return nanoseconds / 1000000;
}
// 每秒调用一次
void followReduction() {
  static unsigned seconds;
  static bool followed;
  if (testReduction && ++seconds > 60) testReduction = 0;
  const int fewer = max(wantedReduction, testReduction);
  const unsigned wanted = gpu_reduced_speed(fullSpeed(), fewer), before = speed.current;
  // GMU 睡着时不问，下一秒再看。启动时已经要求它保持清醒，正常情况下一直是 0
  const uint64_t now = milliseconds();
  const char *what = gpu_speed_step(&speed, wanted, !windows[A650GpuWinGmu].read(GmuPowerState), now);
  const uint64_t until = gpu_speed_trusted_until(&speed, now);
  __atomic_store_n(&speedTrusted, until, __ATOMIC_RELAXED);
  const bool follows = now < until;
  if (what) LOG("speed %u -> %u, reduced by %d: %s, now %u, core clock %u kHz, error %x, failed %u times", before, wanted, fewer, what, speed.current, speed.khz,
                speed.error, speed.tries);
  if (follows != followed) LOG("speed %u, wanted %u: %s", speed.current, wanted, follows ? "follows the temperature" : "too fast or not measured, the processor has to make up for it");
  followed = follows;
}

// 每隔几秒记录一次，用来判断 GMU 和图形核心是否一直正常，以及停在什么时候
void watch(uint32_t id1) {
  const Registers &core = windows[A650GpuWinGmu];
  for (unsigned i = 1; gmuRunning; i++) {
    for (unsigned second = i < 10 ? 1 : 5; second; second--) {
      IOSleep(1000);
      if (!gmuRunning) return;
      followReduction();
      if (coreRunning) gpu_service_tick();
    }
    uint32_t fault = core.read(GmuInterrupts);
    LOG("alive %u: GMU interrupts %08x power state %x, cx %08x, core %08x interrupts %08x", i, fault, core.read(GmuPowerState),
        windows[A650GpuWinGpucc].read(A650_CC_CX_GDSCR), coreRunning ? coreRead(GPU_RBBM_STATUS) : 0,
        coreRunning ? coreRead(GPU_RBBM_INT_0_STATUS) : 0);
    if (fault & 0x29) { logFault(gmuSpace, id1); return; }
  }
}

// GMU 已经在工作：给图形核心供电，然后一步步启动它
void startGraphics(uint32_t id0, uint32_t id1) {
  LOG("step 5: GX power");
  A650GmuGxResult gx;
  const unsigned full = fullSpeed();
  A650GmuStatus status = A650GmuPowerGx(&gmu, full, &gx);
  LOG("GX: speed %u status %d, vote %u error %x, %u polls info %08x, power %08x -> %08x, %s", full, status, gx.vote_status, gx.vote_error, gx.oob_polls, gx.oob_info,
      gx.gx_before, gx.gx_after, gx.gx_on ? "on" : "OFF");
  if (!gx.gx_on) { logFault(gmuSpace, id1); return; }
  speed.hfi = &gmu.hfi;
  speed.wait = waitForAnswer;
  speed.clock = measureClock;
  speed.bandwidth = A650GmuDdrVote ? 1 : 0;
  speed.current = full;
  const Registers &gpu = windows[A650GpuWinGpu];
  LOG("GPU status %08x status3 %08x interrupts %08x, GX gdsc %08x", gpu.read(4 * 0x210), gpu.read(4 * 0x213), gpu.read(4 * 0x201),
      windows[A650GpuWinGpucc].read(A650_CC_GX_GDSCR));
  if (level < 7) return;
  LOG("step 6: command processor");
  // 固件把 GPU 的四个编号登记成一条，找到它的位置
  unsigned entries = id0 & 0xff;
  uint32_t smr[128];
  if (entries > 128) entries = 128;
  for (unsigned i = 0; i < entries; i++) smr[i] = smmu().read(0x800 + 4 * i);
  int slot = gpu_stream_slot(smr, entries, 0, 0x401);
  if (slot != 1) { LOG("stopped: the firmware's GPU entry is at %d, expected 1", slot); return; }
  const GpuServiceWindows view = {&gpu, &windows[A650GpuWinGmu], &smmu(), 0x10000};
  if (!gpu_service_prepare(view, 1, gts7l_gpu_sqe_start, static_cast<size_t>(gts7l_gpu_sqe_end - gts7l_gpu_sqe_start))) return;
  coreRunning = true;
  // 从这里开始，GPU 哪一步停住了都不登记服务：系统没有 GPU 时仍能由 CPU 显示画面，有一个不工作的 GPU 反而会卡住
  if (!gpu_service_start_core()) return gpu_service_give_up();
  if (level < 8) return;
  LOG("step 7: secure mode");
  if (!startZap() || !gpu_service_leave_secure_mode()) return gpu_service_give_up();
  if (level < 9) return;
  LOG("step 8: service");
  uint32_t hang = 0;
  if (PE_parse_boot_argn("gts7l-gpu-hang", &hang, sizeof(hang)) && hang && !gpu_service_test_restart()) return gpu_service_give_up();
  if (!gpu_service_start_interrupts() || !gpu_service_test_coherence()) return gpu_service_give_up();
  if (!gpu_service_publish() || level < 10) return;
  LOG("step 9: Metal");
  gpu_service_publish_metal();
}

void bringUp() {
  unsigned have = 0;
  for (unsigned i = 0; i < A650GpuWindows; i++)
    if (windows[i].adopt(mapPhysical(powerRanges[i].address, powerRanges[i].size, 0))) have |= 1u << i;
  pdc.adopt(mapPhysical(pdcAddress, A650_GMU_PDC_BYTES, 0));
  LOG("level %u, windows %x", level, have);
  bool haveDatabase = readDatabase();

  A650GpuIo io = {nullptr, powerRead, powerWrite, orderAccesses, delay};
  A650GpuResult power;
  LOG("step 1: clocks and power");
  // 图形核心没有供电时不能读它的寄存器，上游按 GX 的状态判断；这一步先不给它 GPU 的窗口
  A650GpuBringup(&io, level < 3 ? level : 3, have & ~(1u << A650GpuWinGpu), &power);
  LOG("GCC ahb %08x -> %08x memnoc %08x dvm %08x misc %08x votes %08x", power.cfg_ahb, power.cfg_ahb_after, power.memnoc, power.dvm, power.misc, power.pll_vote);
  LOG("GPUCC state %d: cx %08x (was %08x, %08x) gx %08x ahb %08x smmu %08x (was %08x) gmu %08x, powered %u clocks %u error %d", power.cc, power.cx_gdscr,
      power.cx_before, power.cx_hwctrl, power.gx_gdscr, power.cc_ahb, power.cc_smmu, power.cc_smmu_before, power.cc_gmu, power.powered_cx,
      power.powered_clocks, power.io_error);
  if (level < 3) return;
  if (power.smmu != A650GpuDone) { LOG("stopped: the SMMU is not reachable (%d)", power.smmu); return; }
  uint32_t id0 = smmu().read(0x20), id1 = smmu().read(0x24);
  logStreams(id0, id1);
  if (level < 4) return;

  LOG("step 2: GMU clocks");
  A650GmuClocksResult clocks;
  int failed = A650GmuClocksEnable(&io, &power, &clocks);
  LOG("GMU clocks: result %d step %u, source %08x/%08x cx_gmu %08x ahb %08x cxo %08x axi %08x memnoc %08x, polls %u %u", failed, clocks.step, clocks.gmu_cmd,
      clocks.gmu_cfg, clocks.cx_gmu, clocks.ahb, clocks.cxo, clocks.axi, clocks.memnoc, clocks.rcg_polls, clocks.branch_polls);
  if (failed || level < 5) return;
  if (!haveDatabase || !pdc.base) { LOG("stopped: no command database or PDC"); return; }

  LOG("step 3: SMMU");
  if (!initializeSmmu(id0, id1) || !gmuMemory.allocate(gmuTables + gmuTableBytes) ||
      !attach(gmuSpace, gmuMemory, gmuPieces, GmuPieces, gmuTables, gmuTableBytes, 32, id0)) { LOG("stopped: no GMU address space"); return; }
  LOG("step 4: GMU firmware");
  gmuRunning = startGmu(id1);
  if (gmuRunning && level >= 6) startGraphics(id0, id1);
  LOG("done");
  if (!speed.current) speedFixed = true;
  watch(id1);
}

void worker(void *, wait_result_t) {
  if (isThisChip()) bringUp(); else LOG("not an SM8250");
  speedFixed = true;   // 没有启动成功，或者 GMU 出错以后不再跟随
  LOG("finished");
  thread_terminate(current_thread());
}
}  // namespace

// 由 Gts7lPlatform 在 bsd_init 里调用
extern "C" void gts7l_gpu_start(void) {
  thread_t thread;
  if (!PE_parse_boot_argn("gts7l-gpu", &level, sizeof(level)) || !level) return;
  int fewer = 0;
  if (PE_parse_boot_argn("gts7l-gpu-reduce", &fewer, sizeof(fewer))) testReduction = fewer;   // 测试用：启动后降低几档，一分钟后恢复
  if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}

// 比平时的档位低几档，0 表示恢复，超过最多能降的就降到最低一档。返回最多能降几档，0 表示降不了：没有启用 GPU、启动失败或者 GMU 停了。
// 只记下来，不等硬件，一秒左右生效；有没有生效由下面的函数回答。图形核心还没有启动时也记住，启动以后照用。任何线程都可以调用
extern "C" int gts7l_gpu_reduce(int levels) {
  unsigned used = 0;
  wantedReduction = levels;
  if (speedFixed || !PE_parse_boot_argn("gts7l-gpu", &used, sizeof(used)) || used < 6) return 0;
  return static_cast<int>(fullSpeed()) - 1;
}

// 要求的降档有没有生效。GMU 一直不答应、频率一直测不清，或者 watch 停住了，返回 false。任何线程都可以调用
extern "C" bool gts7l_gpu_follows(void) { return milliseconds() < __atomic_load_n(&speedTrusted, __ATOMIC_RELAXED); }

// 重启之前调用
extern "C" void gts7l_gpu_stop(void) {
  if (gmuRunning) stopGmu();
}
