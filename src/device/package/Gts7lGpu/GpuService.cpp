// SPDX-License-Identifier: MIT
#include "GpuService.h"
#include "GpuCoherence.h"
#include "GpuCore.h"
#include "GpuStreams.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoTimer.h"
#include <kern/clock.h>

#define LOG(format, ...) IOLog("Gts7lGpu: " format "\n", ##__VA_ARGS__)

extern "C" {
IOReturn native_adreno_publish(NativeAdrenoVm *, NativeAdrenoSubmit *, NativeAdrenoRing *, const NativeAdrenoRingClock *, const NativeAdrenoTimer *,
                               const NativeAdrenoAbiDeviceInfo *, uint32_t input_bits, uint32_t output_bits);
IOService *native_adreno_accelerator_allocate(void);
unsigned native_adreno_accelerator_instance_size(void);
IOService *native_adreno_published_service(void);
OSReturn OSKextLoadKextWithIdentifier(const char *);
void native_adreno_gpu_interrupt(uint32_t status);
void native_adreno_set_restart(NativeAdrenoRestart restart, void *cookie);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);
extern volatile uint64_t native_adreno_fence_wake[8];

// Adreno740 记录的插件进度，布局取自固定版本的 NativeAdrenoPublish.cpp。只用来写日志
struct NativeAdrenoMetalDiag {
  uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens, foreign_type, name_reads, calls, last_selector, last_status, ext[5], tunnel_calls,
      probes, sel_bits[8], mb_maps, mb_calls, marks_total, marks[16], chk[3], type_pass[2], attach_status, inflight, inflight_since_calls, forced_unmaps;
  char opener[3][17], reader[3][17], name_reader[17], starter[3][17], report[64], report2[64];
  uint32_t grants;
};
extern NativeAdrenoMetalDiag native_adreno_metal_diag;
struct NativeAdrenoClientRecord { char name[20]; uint32_t opens, refused, closes, slot, peak_mib, last_refusal; };
extern NativeAdrenoClientRecord native_adreno_client_log[8];
struct NativeAdrenoClientText { char name[20], text[64]; };
extern NativeAdrenoClientText native_adreno_client_text[8];
extern volatile uint32_t native_adreno_mount_fail[4];
extern volatile uint32_t native_adreno_io_coherent;
extern volatile uint32_t native_adreno_cp_aperture[4], native_adreno_cp_check[6], native_adreno_table_switches[8];
}

namespace {
// 上下文 0 归图形核心（固件切换页表时按这个约定），1 归 GMU
enum : unsigned { Bank = 0, AddressSpace = 2, FirstRoute = 1 };
enum : unsigned { Microcode, Ring, Shared, PowerUp, Scratch };  // NativeAdrenoGpuContext 里几块内存的次序
constexpr size_t lineBytes = 64;
static_assert(GpuSqeIova >= 0x1000000 && GpuMemptrsIova >= 0x1000000, "these addresses are on-chip memory on the A650");
// 图形核心的中断是第 300 个共享中断，电平触发；编号从 32 起算。要处理的位取自 Linux 的 A6XX_INT_MASK，
// 去掉了只用于调试的 CP_IB1、CP_IB2 和 CP_RB
constexpr uint32_t gpuInterrupt = 32 + 300, fenceBit = 1u << 20;
constexpr uint32_t errorBits = 1u << 1 | 1u << 6 | 1u << 9 | 1u << 22 | 1u << 23 | 1u << 24 | 1u << 25;
constexpr uint32_t errorLimit = 1000;

GpuServiceWindows at;
NativeAdrenoRing ring;
NativeAdrenoSubmit submissions;
NativeAdrenoTimer timer;
unsigned outputBits;
bool prepared;
uint32_t lastFence;   // 发布之前最后一次提交的编号

// ---- 回调 ----

uint32_t readRegister(uint32_t reg) { return at.gpu->read(4 * reg); }
uint32_t coreRead(void *, uint32_t reg) { return readRegister(reg); }
void coreWrite(void *, uint32_t reg, uint32_t value) { at.gpu->write(4 * reg, value); }
int ringRead(void *, uint32_t reg, uint32_t *value) { *value = readRegister(reg); return 0; }
int ringWrite(void *, uint32_t reg, uint32_t value) { at.gpu->write(4 * reg, value); return 0; }
int order(void *) { barrier(); return 0; }
void delay(void *, unsigned us) { IODelay(us); }
uint64_t microseconds(void *) {
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}
int pause(void *) { IOSleep(1); return 0; }

// 这几块内存 CPU 经过缓存访问，GPU 直接访问内存：写完要写回，读之前要丢掉缓存里的旧内容
int cleanLines(void *, const volatile uint32_t *words, size_t bytes) {
  uintptr_t line = reinterpret_cast<uintptr_t>(words) & ~(lineBytes - 1), end = reinterpret_cast<uintptr_t>(words) + bytes;
  for (; line < end; line += lineBytes) __asm__ volatile("dc cvac, %0" : : "r"(line) : "memory");
  barrier();
  return 0;
}
int dropLines(void *, volatile uint32_t *words, size_t bytes) {
  uintptr_t line = reinterpret_cast<uintptr_t>(words) & ~(lineBytes - 1), end = reinterpret_cast<uintptr_t>(words) + bytes;
  barrier();
  for (; line < end; line += lineBytes) __asm__ volatile("dc civac, %0" : : "r"(line) : "memory");
  barrier();
  return 0;
}

// 在中断里运行：清掉状态、通知完成。错误只记下来，由 gpu_service_tick 打印；出错太多就不再接收错误中断
volatile uint32_t interruptErrors, errorStatus, errorCp;
void interrupted(void *) {
  uint32_t status = readRegister(GPU_RBBM_INT_0_STATUS);
  at.gpu->write(4 * GPU_RBBM_INT_CLEAR_CMD, status);
  if (status & errorBits) {
    errorStatus = errorStatus | (status & errorBits);
    errorCp = readRegister(GPU_CP_INTERRUPT_STATUS);
    interruptErrors = interruptErrors + 1;
    if (interruptErrors == errorLimit) at.gpu->write(4 * GPU_RBBM_INT_0_MASK, fenceBit);
  }
  native_adreno_gpu_interrupt(status);
}

const gpu_io coreIo = {nullptr, coreRead, coreWrite};
const NativeAdrenoRingIo ringIo = {nullptr, ringWrite, ringRead, order, nullptr, nullptr};
const NativeAdrenoRingCache ringCache = {nullptr, cleanLines, dropLines};
const NativeAdrenoRingClock ringClock = {nullptr, microseconds, pause};

volatile uint32_t *words(unsigned buffer) { return static_cast<volatile uint32_t *>(NativeAdrenoGpuContextObject()->buffer(buffer).mapping()); }

// 执行几条命令，等 CP 空闲
bool run(const char *what, const gpu_ring &commands) {
  uint64_t begin = microseconds(nullptr);
  IOReturn status = ring.submitUnfenced(const_cast<const uint32_t *>(commands.words), commands.next);
  if (!status) status = ring.idle(&ringClock, 100000);
  if (status) { LOG("%s: error %x", what, status); gpu_service_log(what); return false; }
  LOG("%s: done in %llu us, interrupts %08x", what, microseconds(nullptr) - begin, readRegister(GPU_RBBM_INT_0_STATUS));
  return true;
}

bool leaveSecureMode() {
  uint32_t space[64];
  gpu_ring commands = {space, 0, sizeof space, 0, 0, 0};
  const uint32_t off = 0;
  return gpu_ring_packet(&commands, 0, GPU_OP_SET_SECURE_MODE, &off, 1) && run("secure mode off", commands);
}
bool initializeProcessor() {
  uint32_t space[64];
  gpu_ring commands = {space, 0, sizeof space, 0, 0, 0};
  return gpu_ring_me_init(&commands, 0) && run("CP start", commands);
}

// 设置寄存器、写保护和时钟门控。每次复位之后都要重做
void setUpCore() {
  gpu_core_setup(&coreIo);
  gpu_core_protect(&coreIo);
  unsigned gate = 1;
  PE_parse_boot_argn("gts7l-gpu-gate", &gate, sizeof(gate));
  if (!gate) return;
  constexpr unsigned shaderClock = 4 * 0x80;   // GX_SPTPRAC_CLOCK_CONTROL，从 GMU 寄存器区的开头算起
  at.gmu->write(shaderClock, at.gmu->read(shaderClock) & ~1u);
  gpu_core_gate_clocks(&coreIo);
  at.gmu->write(shaderClock, at.gmu->read(shaderClock) | 1u);
}

// 用一条命令改写受保护的寄存器，应当没有效果。只用于测试；这之后命令处理器可能已经停下，要复位
bool protectionWorks(uint32_t *number) {
  const uint32_t reg = GPU_RBBM_PERFCTR_GPU_BUSY_MASKED, before = readRegister(reg);
  auto odd = [](uint32_t value) { return static_cast<uint32_t>(~__builtin_popcount(value) & 1); };
  const uint32_t commands[2] = {4u << 28 | odd(reg) << 27 | reg << 8 | odd(1) << 7 | 1, before ^ 0xff};
  uint32_t seen = 0;
  if (ring.submit(commands, 2, number)) return false;
  NativeAdrenoRingFence result = ring.wait(*number, &ringClock, 5000, &seen);
  uint32_t after = readRegister(reg);
  LOG("protection test: %s, %08x -> %08x, wait %d, violation %08x, interrupts %08x", after == before ? "passed" : "FAILED", before, after, result,
      readRegister(GPU_CP_PROTECT_STATUS), readRegister(GPU_RBBM_INT_0_STATUS));
  return after == before;
}

volatile bool interruptsOn;
// GPU 停住时由公共组件调用：复位图形核心，从编号 completed 之后继续。安全固件已经在运行，不用再加载
IOReturn restart(void *, NativeAdrenoRing *target, uint32_t completed) {
  uint64_t begin = microseconds(nullptr);
  gpu_service_log("before the restart");
  // 总线没有确认停下时，之前的命令可能还在写内存：不能清空命令环，也不能让公共组件释放任何内存。返回错误后它会永久保留全部内存
  if (unsigned silent = gpu_core_reset(&coreIo, delay)) {
    LOG("restart: FAILED, the bus did not stop (%x), the GPU stays off", silent);
    return kIOReturnTimeout;
  }
  setUpCore();
  IOReturn status = target->restart(completed);
  if (status) { gpu_core_stop(&coreIo, delay); LOG("restart: ring error %x", status); return status; }
  gpu_ring hardware = {words(Ring), GpuRingIova, GpuRingBytes, 0, 0, GpuMemptrsIova};
  gpu_core_start(&coreIo, &hardware, GpuSqeIova);
  if (!initializeProcessor() || !leaveSecureMode()) {
    unsigned silent = gpu_core_stop(&coreIo, delay);
    LOG("restart: FAILED, the processor does not start, bus %x, the GPU stays off", silent);
    return kIOReturnIOError;
  }
  if (interruptsOn) at.gpu->write(4 * GPU_RBBM_INT_0_MASK, errorBits | fenceBit);
  LOG("restart: done, %llu us", microseconds(nullptr) - begin);
  return kIOReturnSuccess;
}

// 提交并等它完成。只在发布之前用
bool execute(const uint32_t *commands, uint32_t count, uint32_t *seen) {
  uint32_t fence = 0;
  if (ring.submit(commands, count, &fence)) return false;
  lastFence = fence;
  return ring.wait(fence, &ringClock, 100000, seen) == NativeAdrenoRingFenceComplete;
}
bool nothing(uint32_t *seen) {
  const uint32_t zero = 0;
  uint32_t space[16];
  gpu_ring commands = {space, 0, sizeof space, 0, 0, 0};
  return gpu_ring_packet(&commands, 0, GPU_OP_NOP, &zero, 1) && execute(space, commands.next, seen);
}
// 发布之前有命令没有做完：复位，再确认能继续工作
bool recover(const char *what) {
  uint32_t seen = 0;
  const bool ok = !restart(nullptr, &ring, lastFence) && nothing(&seen);
  LOG("%s did not finish, after the restart: %s, fence %u of %u", what, ok ? "working" : "NOT working", seen, lastFence);
  return ok;
}

// 图形核心的实际频率：CP 的 0 号计数器数的是核心时钟
unsigned coreKilohertz() {
  uint64_t begin = microseconds(nullptr);
  uint32_t first = readRegister(GPU_RBBM_PERFCTR_CP_0);
  IODelay(2000);
  uint32_t second = readRegister(GPU_RBBM_PERFCTR_CP_0);
  return static_cast<unsigned>((second - first) * 1000ull / (microseconds(nullptr) - begin));
}
}  // namespace

unsigned gpu_service_clock() { return coreKilohertz(); }
unsigned gpu_service_halt() { return gpu_core_halt_bus(&coreIo, delay); }

void gpu_service_give_up() {
  interruptsOn = false;
  LOG("the GPU is not used, bus %x", gpu_core_stop(&coreIo, delay));
}

void gpu_service_log(const char *when) {
  LOG("%s: read %x write %x, status %08x %08x, interrupts %08x, cp fault %08x interrupts %08x protect %08x status1 %08x, ib %08x%08x %x", when,
      readRegister(GPU_CP_RB_RPTR), readRegister(GPU_CP_RB_WPTR), readRegister(GPU_RBBM_STATUS), readRegister(GPU_RBBM_STATUS3),
      readRegister(GPU_RBBM_INT_0_STATUS), readRegister(GPU_CP_HW_FAULT), readRegister(GPU_CP_INTERRUPT_STATUS), readRegister(GPU_CP_PROTECT_STATUS),
      readRegister(GPU_CP_STATUS_1), readRegister(GPU_CP_IB1_BASE + 1), readRegister(GPU_CP_IB1_BASE), readRegister(GPU_CP_IB1_REM_SIZE));
  uint32_t id1 = at.smmu->read(0x24), page = id1 >> 31 ? 0x10000 : 0x1000, bank = (page << ((id1 >> 28 & 7) + 1)) + Bank * page;
  LOG("SMMU global fault %08x, GPU fault %08x address %08x%08x syndrome %08x", at.smmu->read(0x48), at.smmu->read(bank + 0x58), at.smmu->read(bank + 0x64),
      at.smmu->read(bank + 0x60), at.smmu->read(bank + 0x68));
}

// 各进程的插件走到了哪一步：只在有变化时写日志。0x6800 进入，6801 找到 Turnip，6802 设备已建好，6803 交给系统，68f1 没有 Turnip，68f2 没有设备
static void reportClients() {
  static uint32_t marks, opens[8], refused[8], closes[8], foreign;
  static char report[2][64], text[8][64];
  const NativeAdrenoMetalDiag &diag = native_adreno_metal_diag;
  uint32_t total = diag.marks_total;
  if (total != marks) {
    char line[16 * 5 + 1] = "";
    uint32_t first = total - marks > 16 ? total - 16 : marks;
    for (uint32_t i = first, at = 0; i != total; i++, at += 5) snprintf(line + at, sizeof line - at, " %04x", diag.marks[i & 15] & 0xffff);
    LOG("plugin marks %u to %u:%s, last started by %.16s", first, total, line, diag.starter[0]);
    marks = total;
  }
  const char *const lines[2] = {diag.report, diag.report2};
  for (unsigned i = 0; i < 2; i++) {
    if (!strncmp(report[i], lines[i], sizeof report[i])) continue;
    strlcpy(report[i], lines[i], sizeof report[i]);
    LOG("plugin report %u: %s", i + 1, report[i]);
  }
  for (unsigned i = 0; i < 8; i++) {
    const NativeAdrenoClientRecord &client = native_adreno_client_log[i];
    if (client.opens != opens[i] || client.refused != refused[i] || client.closes != closes[i]) {
      opens[i] = client.opens; refused[i] = client.refused; closes[i] = client.closes;
      LOG("client %.19s: opened %u closed %u refused %u (%x), %u MiB", client.name, opens[i], closes[i], refused[i], client.last_refusal, client.peak_mib);
    }
    if (strncmp(text[i], native_adreno_client_text[i].text, sizeof text[i])) {
      strlcpy(text[i], native_adreno_client_text[i].text, sizeof text[i]);
      LOG("client %.19s says: %s", native_adreno_client_text[i].name, text[i]);
    }
  }
  if (diag.foreign_opens != foreign) {
    foreign = diag.foreign_opens;
    LOG("other opens %u, type %x; mount failure %x %x", foreign, diag.foreign_type, native_adreno_mount_fail[0], native_adreno_mount_fail[1]);
  }
}

void gpu_service_tick() {
  reportClients();
  static uint32_t reported;
  uint32_t errors = interruptErrors;
  if (errors == reported) return;
  reported = errors;
  LOG("%u error interrupts, kinds %08x, cp %08x", errors, errorStatus, errorCp);
  gpu_service_log("error interrupt");
}

bool gpu_service_start_interrupts() {
  uint32_t line = 0;
  uint64_t core = 0;
  at.gpu->write(4 * GPU_RBBM_INT_CLEAR_CMD, 0xffffffff);
  IOReturn status = armcpu_spi_attach(gpuInterrupt, false, interrupted, nullptr, &line, &core);
  if (!status) {
    interruptsOn = true;
    at.gpu->write(4 * GPU_RBBM_INT_0_MASK, errorBits | fenceBit);
  }
  barrier();
  // 提交一次空的完成标志，确认中断能到
  uint32_t seen = 0;
  uint64_t before = native_adreno_fence_wake[1];
  const bool finished = nothing(&seen);
  IOSleep(2);
  const uint64_t arrived = native_adreno_fence_wake[1] - before;
  LOG("interrupt %u: line %x core %llx, fence %u of %u error %x, arrived %llu", gpuInterrupt, line, core, seen, lastFence, status, arrived);
  if (finished && !arrived) LOG("interrupts do not arrive, finished work is found by polling");
  return finished || recover("interrupt test");
}

bool gpu_service_prepare(const GpuServiceWindows &windows, unsigned firmwareSlot, const uint8_t *microcode, size_t bytes) {
  at = windows;
  if (bytes < 8 || bytes % 4 || bytes - 4 > GpuSqeBytes) { LOG("microcode has %zu bytes", bytes); return false; }
  // 固件用一条带掩码的登记放行 GPU 的四个编号，这里换成四条。先让这四个位置都处于“拒绝”状态，别人占用的不动
  for (unsigned slot = FirstRoute; slot < FirstRoute + 4; slot++) {
    if (slot != firmwareSlot && at.smmu->read(0x800 + 4 * slot) >> 31) { LOG("SMMU entry %u is in use: %08x", slot, at.smmu->read(0x800 + 4 * slot)); return false; }
    at.smmu->write(0xc00 + 4 * slot, GPU_S2CR_FAULT);
    at.smmu->write(0x800 + 4 * slot, 0);
  }
  barrier();
  NativeAdrenoGmuContextReport report = {};
  IOReturn status = NativeAdrenoGpuContextBringup(reinterpret_cast<volatile uint8_t *>(const_cast<uint32_t *>(at.smmu->base)), at.smmuBytes, Bank, AddressSpace,
                                                  FirstRoute, 0, FirstRoute + 1, 1, nullptr, &report);
  LOG("GPU address space: status %x step %u, program %u phase %u, routes %u phase %u verified %u, %u bits in %u bits out, tcr %08x ttbr %llx", status,
      report.step, report.program_status, report.program_phase, report.route_status, report.route_phase, report.routes_verified,
      NativeAdrenoGpuContextInputBits(), report.output_bits, report.image.tcr, report.image.ttbr0);
  if (status) return false;
  outputBits = report.output_bits;
  volatile uint32_t *code = words(Microcode);
  for (size_t i = 4; i < bytes; i += 4) {
    uint32_t word;
    memcpy(&word, microcode + i, 4);
    code[i / 4 - 1] = word;
  }
  cleanLines(nullptr, code, bytes - 4);
  LOG("microcode version %x", code[0] & 0xfff);
  return prepared = true;
}

bool gpu_service_start_core() {
  if (!prepared) return false;
  setUpCore();
  LOG("core set up, status %08x, modes %08x %08x, clock gating %08x, protection %x", readRegister(GPU_RBBM_STATUS), readRegister(GPU_CP_ADDR_MODE_CNTL),
      readRegister(GPU_RB_NC_MODE_CNTL), readRegister(GPU_RBBM_CLOCK_CNTL), readRegister(GPU_CP_PROTECT_CNTL));
  IOReturn status = ring.attach(&ringIo, &ringCache, const_cast<uint32_t *>(words(Ring)), GpuRingBytes, GpuRingIova, const_cast<uint32_t *>(words(Shared)),
                                GpuPageBytes, GpuMemptrsIova);
  if (status) { LOG("ring: error %x", status); return false; }
  gpu_ring hardware = {words(Ring), GpuRingIova, GpuRingBytes, 0, 0, GpuMemptrsIova};
  gpu_core_start(&coreIo, &hardware, GpuSqeIova);
  return initializeProcessor();
}

bool gpu_service_leave_secure_mode() {
  if (!leaveSecureMode()) return false;
  LOG("core clock %u kHz", coreKilohertz());
  uint32_t space[64];
  gpu_ring commands = {space, 0, sizeof space, 0, 0, 0};
  // 让 GPU 写一个数，再用完成标志确认
  const uint32_t store[3] = {static_cast<uint32_t>(GpuScratchIova), static_cast<uint32_t>(GpuScratchIova >> 32), 0x650a870};
  if (!gpu_ring_packet(&commands, 0, GPU_OP_MEM_WRITE, store, 3)) return false;
  uint32_t fence = 0, seen = 0;
  uint64_t begin = microseconds(nullptr);
  IOReturn status = ring.submit(space, commands.next, &fence);
  NativeAdrenoRingFence result = status ? NativeAdrenoRingFenceArgument : ring.wait(fence, &ringClock, 100000, &seen);
  volatile uint32_t *scratch = words(Scratch);
  dropLines(nullptr, scratch, 64);
  LOG("GPU wrote %08x (expected %08x), fence %u of %u, error %x result %d, %llu us", scratch[0], store[2], seen, fence, status, result, microseconds(nullptr) - begin);
  if (result == NativeAdrenoRingFenceComplete && scratch[0] == store[2]) return true;
  gpu_service_log("memory write");
  return false;
}

// 一致性自检。设备树没有给 GPU 的 SMMU 写 dma-coherent，那说的是页表的读取；数据访问是否一致由页表里的属性决定，
// Linux 的 a650 条目把它列为支持（ADRENO_QUIRK_HAS_CACHED_COHERENT）。这里在本机上实测，不靠推断。
// coherent 为假时用不经过缓存的映射做对照：那种映射应当读到旧数据，否则说明测试分辨不出差别
enum class Measured { Yes, NoMemory, Stopped };   // NoMemory：映射不了或者取消不了，GPU 本身没有停
constexpr unsigned coherenceTries = 3;
// 每次测量用一块。命令没有做完时 GPU 可能还会读写它，所以 CPU 不再碰这块内存，映射也留着，等复位确认以后才收回。
// 解除映射没有成功时，GPU 仍能找到这块内存：内存和地址都不能再用，直到解除成功
struct TestPage {
  NativeAdrenoMemory memory;
  uint64_t handle = 0;
  bool mapped = false;
  IOReturn release() {
    const IOReturn status = mapped ? NativeAdrenoGpuContextVm()->unmap(handle) : kIOReturnSuccess;
    if (!status) { mapped = false; memory.release(); }
    return status;
  }
};
static TestPage testPages[2 * coherenceTries];
constexpr uint64_t testIova = 0x40000000;   // 远离片上缓存占用的低地址和内核的其他内存，各进程的地址从 4 GiB 开始，也不会用到这里

// 收回还在映射中的自检页。全部收回、地址可以再用时返回真
static bool releaseTestPages() {
  for (TestPage &page : testPages) {
    if (!page.mapped) continue;
    if (const IOReturn status = page.release()) {
      LOG("coherence test: unmap error %x, its memory is NOT given back and address %llx is not used again", status, testIova);
      return false;
    }
    LOG("coherence test: its memory is given back");
  }
  return true;
}

static Measured measureCoherence(bool coherent, TestPage &page, gpu_coherence *result) {
  constexpr unsigned Lines = 64, Step = lineBytes / 4, Rounds = 16, Batch = 32, PageWords = 1024;
  NativeAdrenoVm *vm = NativeAdrenoGpuContextVm();
  const uint64_t iova = testIova;
  *result = {};
  if (!releaseTestPages()) return Measured::NoMemory;
  IOReturn status = vm ? page.memory.allocate(2 * 4 * PageWords, outputBits, true, 0x10000) : kIOReturnNotReady;
  if (!status) status = vm->map(&page.memory, 0, iova, ArmSmmu4KRead | ArmSmmu4KWrite, coherent, coherent ? 3 : 2, &page.handle);
  page.mapped = !status;
  if (status) { LOG("coherence test: memory error %x", status); page.release(); return Measured::NoMemory; }
  volatile uint32_t *from = static_cast<volatile uint32_t *>(page.memory.mapping()), *to = from + PageWords;
  const uint64_t fromIova = iova, toIova = iova + 4 * PageWords;
  // 让 GPU 对每一行执行一条命令：copy 时从 from 复制到 to，否则直接写入 to
  auto touchLines = [&](bool copy, uint32_t value) {
    for (unsigned first = 0; first < Lines; first += Batch) {
      uint32_t space[256], seen = 0;
      gpu_ring commands = {space, 0, sizeof space, 0, 0, 0};
      for (unsigned i = first; i < first + Batch; i++) {
        uint64_t source = fromIova + i * lineBytes, target = toIova + i * lineBytes;
        const uint32_t move[5] = {0, static_cast<uint32_t>(target), static_cast<uint32_t>(target >> 32), static_cast<uint32_t>(source), static_cast<uint32_t>(source >> 32)};
        const uint32_t store[3] = {move[1], move[2], value + i};
        if (!(copy ? gpu_ring_packet(&commands, 0, GPU_OP_MEM_TO_MEM, move, 5) : gpu_ring_packet(&commands, 0, GPU_OP_MEM_WRITE, store, 3))) return false;
      }
      if (!gpu_ring_packet(&commands, 0, GPU_OP_WAIT_MEM_WRITES, nullptr, 0) || !execute(space, commands.next, &seen)) return false;
    }
    return true;
  };
  // 有命令没做完就立即返回，之后不再读写 from 和 to，也不清理它们的缓存
  auto runRound = [&](unsigned round) {
    const uint32_t old = 0x01000000 + round * 0x1000, fresh = 0x02000000 + round * 0x1000, stored = 0x03000000 + round * 0x1000;
    // GPU 读：内存里是旧值，新值只写进 CPU 缓存
    for (unsigned i = 0; i < Lines; i++) { from[i * Step] = old + i; to[i * Step] = 0; }
    dropLines(nullptr, from, 2 * 4 * PageWords);
    for (unsigned i = 0; i < Lines; i++) from[i * Step] = fresh + i;
    barrier();
    if (!touchLines(true, 0)) return false;
    dropLines(nullptr, to, 4 * PageWords);
    for (unsigned i = 0; i < Lines; i++) {
      uint32_t value = to[i * Step];
      result->lines++;
      result->readNew += value == fresh + i;
      result->readOld += value == old + i;
    }
    // GPU 写：CPU 缓存里先有旧值，写完之后不清缓存直接读
    for (unsigned i = 0; i < Lines; i++) to[i * Step] = old + i;
    cleanLines(nullptr, to, 4 * PageWords);
    for (unsigned i = 0; i < Lines; i++) (void)to[i * Step];
    if (!touchLines(false, stored)) return false;
    for (unsigned i = 0; i < Lines; i++) result->writeSeen += to[i * Step] == stored + i;
    dropLines(nullptr, to, 4 * PageWords);
    for (unsigned i = 0; i < Lines; i++) result->written += to[i * Step] == stored + i;
    return true;
  };
  bool ran = true;
  for (unsigned round = 0; ran && round < Rounds; round++) ran = runRound(round);
  const IOReturn removed = ran ? page.release() : kIOReturnBusy;
  LOG("coherence test, %s mapping: %s, %u lines, GPU read %u new %u old, CPU saw %u of %u writes, unmap %x", coherent ? "coherent" : "plain",
      ran ? "ran" : "FAILED, its memory waits for the restart", result->lines, result->readNew, result->readOld, result->writeSeen, result->written, removed);
  return !ran ? Measured::Stopped : removed ? Measured::NoMemory : Measured::Yes;
}

bool gpu_service_test_coherence() {
  uint32_t wanted = 1;
  PE_parse_boot_argn("gts7l-gpu-coherent", &wanted, sizeof wanted);
  gpu_coherence_verdict verdict = GPU_UNCLEAR;
  for (unsigned i = 0; wanted && verdict == GPU_UNCLEAR && i < coherenceTries; i++) {
    gpu_coherence plain, cached;
    Measured measured = measureCoherence(false, testPages[2 * i], &plain);
    if (measured == Measured::Yes) measured = measureCoherence(true, testPages[2 * i + 1], &cached);
    // 没有打开一致内存时，公共组件按原来的办法清理缓存，只是慢一些
    if (measured == Measured::Stopped) {
      if (!recover("coherence test")) return false;
      // 总线确认停下、新的命令也做完了，旧命令不会再碰那块内存。收不回来时 GPU 照常使用，只是那块内存一直留着
      releaseTestPages();
      return true;
    }
    if (measured == Measured::NoMemory) return true;
    verdict = gpu_coherence_judge(&plain, &cached);
    if (verdict == GPU_COHERENT) native_adreno_io_coherent = 1;
    LOG("coherent memory %s, the plain mapping %s", verdict == GPU_COHERENT ? "on" : "off", verdict == GPU_UNCLEAR ? "looked the same" : "differed as expected");
  }
  return true;
}

bool gpu_service_test_restart() {
  // 等一个永远不会出现的值（CP_WAIT_REG_MEM：相等时继续，读内存）
  const uint64_t target = GpuScratchIova + 0x40;
  const uint32_t forever[6] = {3 | 1u << 4, static_cast<uint32_t>(target), static_cast<uint32_t>(target >> 32), 0xdead, 0xffffffff, 16}, nothing = 0;
  uint32_t space[64], hung = 0, next = 0, seen = 0;
  gpu_ring commands = {space, 0, sizeof space, 0, 0, 0};
  if (!gpu_ring_packet(&commands, 0, GPU_OP_WAIT_REG_MEM, forever, 6) || ring.submit(space, commands.next, &hung)) return false;
  NativeAdrenoRingFence stuck = ring.wait(hung, &ringClock, 20000, &seen);
  if (stuck != NativeAdrenoRingFenceTimeout) { LOG("hang test: the GPU did not stop (%d)", stuck); return false; }
  if (restart(nullptr, &ring, hung)) return false;
  uint32_t refused = 0;
  if (!protectionWorks(&refused) || restart(nullptr, &ring, refused)) return false;
  commands.next = 0;
  IOReturn status = gpu_ring_packet(&commands, 0, GPU_OP_NOP, &nothing, 1) ? ring.submit(space, commands.next, &next) : kIOReturnError;
  NativeAdrenoRingFence result = status ? NativeAdrenoRingFenceArgument : ring.wait(next, &ringClock, 100000, &seen);
  LOG("hang test: %s, fence %u of %u after the restart, error %x", result == NativeAdrenoRingFenceComplete ? "passed" : "FAILED", seen, next, status);
  return result == NativeAdrenoRingFenceComplete;
}

bool gpu_service_publish() {
  // 数值来自 Linux v6.6 的 adreno_device.c、a6xx_gpu.c 和本机设备树（最高 bank 位 16，UBWC 4.0）
  static NativeAdrenoAbiDeviceInfo info;
  unsigned inputBits = NativeAdrenoGpuContextInputBits();
  info.chip_id = 0x06050002;
  info.gmem_bytes = 1152 * 1024;
  info.gmem_base = 0;   // A650 这一代从 0 开始，其他 A6xx 是 0x100000
  info.uche_trap_base = 0x1fffffffff000;
  info.va_start = GpuClientVaStart;
  info.va_size = (1ull << inputBits) - GpuClientVaStart;
  info.highest_bank_bit = 16;
  info.ubwc_swizzle = 6;
  info.macrotile_mode = 0;
  info.ubwc_version = 4;
  info.flags = NativeAdrenoDeviceClientIova;
  static const NativeAdrenoTimeIo timeIo = {nullptr, ringRead};
  IOReturn status = timer.attach(&timeIo, NativeAdrenoTimeCp);
  if (!status) status = submissions.attach(NativeAdrenoGpuContextVm(), &ring);
  if (status) { LOG("submission: error %x", status); return false; }
  ring.setTimeline(true);
  // 由 CP 切换每个程序的页表；上游发布时会实际试一次，不成功就改由 CPU 切换
  native_adreno_set_restart(restart, nullptr);
  native_adreno_cp_aperture[0] = 1;
  native_adreno_cp_aperture[1] = 0;
  status = native_adreno_publish(NativeAdrenoGpuContextVm(), &submissions, &ring, &ringClock, &timer, &info, inputBits, outputBits);
  LOG("published: status %x, table mode %u, check %x (%x %x %x %x %x %x), %u switches", status, native_adreno_cp_aperture[3], native_adreno_cp_aperture[2],
      native_adreno_cp_check[0], native_adreno_cp_check[1], native_adreno_cp_check[2], native_adreno_cp_check[3], native_adreno_cp_check[4],
      native_adreno_cp_check[5], native_adreno_table_switches[0]);
  if (status || native_adreno_cp_aperture[2]) gpu_service_log("publish");
  return !status;
}

// iPadOS 的 Metal 按 IOAcceleratorES 查找 GPU，再按下面两个属性从 /System/Library/Extensions 加载插件
bool gpu_service_publish_metal() {
  // 父类在预链接的 IOGPUFamily 里，必须先启动它
  OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
  const OSSymbol *name = OSSymbol::withCString("IOAcceleratorES");
  const OSMetaClass *parent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
  OSSafeReleaseNULL(name);
  if (loaded != kOSReturnSuccess || !parent || parent->getClassSize() != native_adreno_accelerator_instance_size()) {
    LOG("Metal: IOGPUFamily %x, base class %u bytes, expected %u", loaded, parent ? parent->getClassSize() : 0, native_adreno_accelerator_instance_size());
    return false;
  }
  IOService *provider = native_adreno_published_service(), *accelerator = provider ? native_adreno_accelerator_allocate() : nullptr;
  OSDictionary *properties = OSDictionary::withCapacity(3);
  bool ok = accelerator && properties;
  // 原版沙盒规则里没有这个驱动，由名单决定谁能打开 GPU（内核补丁 zzw-native-adreno-sandbox-grant.patch 和 gpu-programs.patch，
  // 名称比较前 16 个字符）。原版系统允许所有程序使用 GPU，这里也一样；mediaserverd 用到插件不支持的格式，会反复崩溃，暂时排除。
  // 启动参数 gts7l-gpu-clients 可以换成别的名单，all 表示不排除任何程序
  static char clients[256] = "-mediaserverd,*";
  PE_parse_boot_argn("gts7l-gpu-clients", clients, sizeof clients);
  if (!strcmp(clients, "all")) strlcpy(clients, "*", sizeof clients);   // 打包工具不接受参数里的星号
  const char *const values[][2] = {{"MetalPluginName", "NativeAdrenoMetal"}, {"MetalPluginClassName", "NativeAdrenoMetalDevice"},
                                   {"NativeSandboxGrantProcess", clients}};
  for (auto &v : values) {
    OSString *text = ok ? OSString::withCString(v[1]) : nullptr;
    ok = text && properties->setObject(v[0], text);
    OSSafeReleaseNULL(text);
  }
  ok = ok && accelerator->init(properties) && accelerator->attach(provider);
  if (ok && !accelerator->start(provider)) { accelerator->detach(provider); ok = false; }
  if (ok) accelerator->registerService(); else OSSafeReleaseNULL(accelerator);
  OSSafeReleaseNULL(properties);
  LOG("Metal: accelerator %s", ok ? "registered" : "FAILED");
  return ok;
}
