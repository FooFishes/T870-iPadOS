// 验证 GpuService.cpp 的失败路径：总线不回应、命令做不完、收不到中断。用一个模拟的图形核心执行命令环，时间只在驱动等待时前进。
// 编译：gcc -c -I. GpuCore.c GpuStreams.c，再 g++ -std=c++17 -O1 -Wno-subobject-linkage -Itests/host/service -Itests/host -I. -I<UniXNU>/drivers/Adreno740
//       -I<UniXNU>/kits/AdrenoPM4 tests/gpu_service_test.cpp A650Ring.cpp GpuCore.o GpuStreams.o <AdrenoPM4.c 编译出的目标文件>
#include <csignal>
#include <cstdlib>
#include <new>
#include "Fake.h"
// 电脑上没有这些缓存指令，改为记下它们处理的地址：cleanLines 和 dropLines 里 line 是缓存行，其他地方是这里的 0。必须在系统头文件之后
static const uintptr_t line = 0;
static void maintained(uintptr_t address);
#define __asm__ maintained(line); if (0) asm
#include "../GpuService.cpp"
#undef __asm__

namespace {
unsigned checks, failures;
void check(bool ok, const char *what) { checks++; if (!ok && failures++ < 20) printf("失败：%s\n", what); }

constexpr unsigned registerWords = 0x10000;
uint32_t gpuRegisters[registerWords], gmuRegisters[0x1000], smmuRegisters[0x10000 / 4];
Registers gpuWindow, gmuWindow, smmuWindow;
NativeAdrenoGpuContext context;
NativeAdrenoVm space;
uint64_t clockUs;
std::string output;
void (*handler)(void *);

// 模拟的图形核心。answers 是总线会回应的步骤（位 0 到 2），复位以后换成 answersAfter
struct {
  unsigned answers = 7, answersAfter = 7, resets, stuckAfter = ~0u, executed;
  bool interrupts = true, attach = true, dead, resetting;
  // GPU 停住时可能还在使用的内存。从停住到收回之间，CPU 读写（按页计）和清理缓存都不应发生
  uint8_t *busy;
  size_t busyBytes;
  unsigned stalls, touched, cleaned, givenBackEarly;
  uint32_t reader;

  uint32_t *host(uint64_t iova) {
    if (iova == GpuMemptrsIova + 4) return const_cast<uint32_t *>(words(Shared)) + 1;
    if (iova >= GpuScratchIova && iova < GpuScratchIova + 4096) return const_cast<uint32_t *>(words(Scratch)) + (iova - GpuScratchIova) / 4;
    for (auto &entry : space.mapped) if (iova >= entry.first && iova < entry.first + entry.second->words.size() * 4) return entry.second->words.data() + (iova - entry.first) / 4;
    return nullptr;
  }
  void stall() {
    dead = true;
    stalls++;
    stuckAfter = ~0u;
    gpuRegisters[GPU_RBBM_STATUS] = 0x800001;
    if (space.mapped.empty()) return;
    auto &words = space.mapped.begin()->second->words;
    busy = reinterpret_cast<uint8_t *>(words.data());
    busyBytes = words.size() * 4;
    mprotect(busy, busyBytes, PROT_NONE);
  }
  bool uses(uintptr_t address) const { return busy && address - reinterpret_cast<uintptr_t>(busy) < busyBytes; }
  void step() {
    uint32_t *r = gpuRegisters;
    if (r[GPU_RBBM_SW_RESET_CMD]) { resetting = true; return; }
    if (resetting) { resetting = false; resets++; answers = answersAfter; reader = 0; dead = false; r[GPU_RBBM_STATUS] = 0; }
    r[GPU_RBBM_GBIF_HALT + 1] = r[GPU_RBBM_GBIF_HALT] & (answers & 1);
    r[GPU_GBIF_HALT + 1] = r[GPU_GBIF_HALT] & (answers >> 1 & 3);
    const bool halted = r[GPU_CP_SQE_CNTL] != 1 || r[GPU_GBIF_HALT] || r[GPU_RBBM_GBIF_HALT];
    const volatile uint32_t *commands = words(Ring);
    while (!halted && !dead && reader != r[GPU_CP_RB_WPTR]) {
      if (executed++ >= stuckAfter) { stall(); break; }
      const uint32_t header = commands[reader], type = header >> 28, count = type == 7 ? header & 0x3fff : header & 0x7f, op = header >> 16 & 0x7f;
      uint32_t p[16] = {};
      for (uint32_t i = 0; i < count && i < 16; i++) p[i] = commands[(reader + 1 + i) % (GpuRingBytes / 4)];
      if (type == 7 && op == GPU_OP_MEM_WRITE) { if (uint32_t *to = host(p[0] | static_cast<uint64_t>(p[1]) << 32)) *to = p[2]; }
      if (type == 7 && op == GPU_OP_MEM_TO_MEM) {
        uint32_t *to = host(p[1] | static_cast<uint64_t>(p[2]) << 32), *from = host(p[3] | static_cast<uint64_t>(p[4]) << 32);
        if (to && from) *to = *from;
      }
      if (type == 7 && op == GPU_OP_EVENT_WRITE && count == 4) {
        *host(p[1] | static_cast<uint64_t>(p[2]) << 32) = p[3];
        if (interrupts && handler && r[GPU_RBBM_INT_0_MASK] & fenceBit) { r[GPU_RBBM_INT_0_STATUS] = fenceBit; handler(nullptr); }
      }
      reader = (reader + 1 + count) % (GpuRingBytes / 4);
    }
    r[GPU_CP_RB_RPTR] = reader;
  }
} core;

// 读写了不可访问的页：记下来，放开这一页再继续
void touch(int, siginfo_t *info, void *) {
  const uintptr_t address = reinterpret_cast<uintptr_t>(info->si_addr);
  if (!core.uses(address)) { signal(SIGSEGV, SIG_DFL); return; }
  core.touched++;
  mprotect(reinterpret_cast<void *>(address & ~4095ull), 4096, PROT_READ | PROT_WRITE);
}

// 重新开始一次启动
void boot() {
  // 上一轮故意保留的内存在这里才收回，真机上不会
  for (auto &page : testPages) page = {};
  space = {};
  memset(gpuRegisters, 0, sizeof gpuRegisters);
  ring.~NativeAdrenoRing();
  new (&ring) NativeAdrenoRing;
  core = {};
  prepared = interruptsOn = false;
  lastFence = 0;
  handler = nullptr;
  native_adreno_io_coherent = 0;
  output.clear();
  const size_t sizes[5] = {GpuSqeBytes, GpuRingBytes, GpuPageBytes, GpuPageBytes, GpuPageBytes};
  for (unsigned i = 0; i < 5; i++) { context.buffers[i] = {}; context.buffers[i].allocate(sizes[i], 36, true, 0); }
  static const uint8_t microcode[64] = {};
  const GpuServiceWindows view = {&gpuWindow, &gmuWindow, &smmuWindow, sizeof smmuRegisters};
  check(gpu_service_prepare(view, 1, microcode, sizeof microcode) && gpu_service_start_core() && gpu_service_leave_secure_mode(), "启动图形核心");
}
bool said(const char *text) { return output.find(text) != std::string::npos; }
bool stopped() { return gpuRegisters[GPU_CP_SQE_CNTL] == 3 && !gpuRegisters[GPU_RBBM_INT_0_MASK] && gpuRegisters[GPU_GBIF_HALT] && gpuRegisters[GPU_RBBM_GBIF_HALT]; }
unsigned heldBlocks() { unsigned n = 0; for (auto &page : testPages) n += page.memory.held; return n; }

void normal() {
  boot();
  check(gpu_service_start_interrupts() && interruptsOn && said("arrived 1"), "中断正常");
  check(gpu_service_test_coherence(), "自检之后 GPU 正常");
  // 电脑上的对照组总是读到新值，说明不了问题
  check(!native_adreno_io_coherent && said("looked the same") && space.unmapped == 2 * coherenceTries, "对照组分不出差别时不打开");
  check(space.mapped.empty() && !heldBlocks() && !core.resets, "用过的内存都还回去");
}

void interrupts() {
  boot();
  core.interrupts = false;
  check(gpu_service_start_interrupts() && said("found by polling"), "没有中断时改用定时查看");
  boot();
  core.attach = false;
  check(gpu_service_start_interrupts() && !interruptsOn && !gpuRegisters[GPU_RBBM_INT_0_MASK] && said("found by polling"), "接不上中断时改用定时查看");
  boot();
  core.stuckAfter = core.executed;
  check(gpu_service_start_interrupts() && core.resets == 1 && gpuRegisters[GPU_RBBM_INT_0_MASK] == (errorBits | fenceBit), "命令做不完时复位一次");
  boot();
  core.stuckAfter = core.executed;
  core.answers = core.answersAfter = 0;
  check(!gpu_service_start_interrupts(), "复位不了时不能继续");
  gpu_service_give_up();
  check(stopped(), "停用以后不再执行命令");
}

// 报告里的情况：自检的命令超时。超时以后不能再碰那块内存；复位确认之前不能取消映射或者释放，确认之后收回。
// 每轮四批，每批 34 条命令，步长 7 会让每一批都停住过
void timeouts() {
  for (unsigned skip = 0; skip < 400; skip += 7)
    for (const bool answers : {true, false}) {
      boot();
      check(gpu_service_start_interrupts(), "中断正常");
      core.stuckAfter = core.executed + skip;
      if (!answers) core.answers = core.answersAfter = 0;
      const bool alive = gpu_service_test_coherence();
      check(alive == answers && !native_adreno_io_coherent, "超时后不打开一致内存，能复位才继续");
      check(core.stalls == 1 && !core.touched, "超时以后不再读写那块内存");
      check(!core.cleaned, "超时以后不再清理那块内存的缓存");
      check(!core.givenBackEarly, "复位确认之前不收回");
      if (alive) {
        uint32_t seen = 0;
        check(!heldBlocks() && space.mapped.empty(), "复位确认以后收回");
        check(nothing(&seen) && seen == lastFence, "复位以后可以继续");
      } else {
        check(heldBlocks() == 1 && space.mapped.size() == 1 && space.mapped.begin()->second->held, "没有确认复位时一直留着");
      }
    }
}

// 复核里的情况：解除映射失败。GPU 恢复了，那块内存却没有收回，两件事要分开说；地址在解除成功之前不能再用
void quarantine() {
  for (const bool timeout : {true, false}) {
    boot();
    check(gpu_service_start_interrupts(), "中断正常");
    if (timeout) core.stuckAfter = core.executed + 40;
    space.stuck = true;
    check(gpu_service_test_coherence(), "GPU 本身正常，可以继续使用");
    NativeAdrenoMemory *const kept = heldBlocks() == 1 && space.mapped.size() == 1 ? space.mapped.begin()->second : nullptr;
    check(kept && kept->held, "解除不了时一直留着");
    check(!said("given back after") && !said("memory is given back"), "没有收回就不能说收回了");
    check(!timeout || (said("after the restart: working") && said("NOT given back")), "分开报告恢复和收回");
    // 再测一次：地址还被占着，不能映射新的内存，旧的也不能释放
    check(gpu_service_test_coherence() && said("NOT given back"), "地址隔离时不再测");
    check(kept && kept->held && heldBlocks() == 1 && space.mapped.size() == 1 && space.mapped.begin()->second == kept, "旧的内存和地址都不动");
    space.stuck = false;
    check(gpu_service_test_coherence() && said("memory is given back") && !heldBlocks() && space.mapped.empty(), "解除成功以后才能再用");
  }
}

// 报告里的情况：八种应答组合
void restarts() {
  for (unsigned first = 0; first < 8; first++)
    for (unsigned second = 0; second < 8; second++) {
      boot();
      check(gpu_service_start_interrupts(), "中断正常");
      const_cast<uint32_t *>(words(Ring))[7] = 0x12345678;
      core.answers = first;
      core.answersAfter = second;
      const IOReturn status = restart(nullptr, &ring, lastFence);
      if (first == 7 || second == 7) {
        uint32_t seen = 0;
        core.answers = 7;
        check(!status && nothing(&seen) && seen == lastFence, "总线确认停下以后重新开始");
      } else {
        check(status == kIOReturnTimeout && stopped() && words(Ring)[7] == 0x12345678, "总线没有回应时报告失败，命令环不清空，GPU 保持停止");
      }
      check(core.resets == 1, "只复位一次");
    }
}
}  // namespace

static void maintained(uintptr_t address) { core.cleaned += core.uses(address); }
IOReturn NativeAdrenoVm::unmap(uint64_t handle) {
  if (stuck) return kIOReturnBusy;
  unmapped++;
  core.givenBackEarly += core.busy && !core.resets;
  core.busy = nullptr;
  return mapped.erase(handle) ? kIOReturnSuccess : kIOReturnBadArgument;
}
IOReturn NativeAdrenoGpuContextBringup(volatile uint8_t *, size_t, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void *, NativeAdrenoGmuContextReport *report) { report->output_bits = 36; return 0; }
unsigned NativeAdrenoGpuContextInputBits() { return 39; }
NativeAdrenoGpuContext *NativeAdrenoGpuContextObject() { return &context; }
NativeAdrenoVm *NativeAdrenoGpuContextVm() { return &space; }
void IODelay(unsigned us) { clockUs += us; core.step(); }
void IOSleep(unsigned ms) { clockUs += 1000 * ms; core.step(); }
uint64_t mach_absolute_time() { return clockUs++; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t * 1000; }
bool PE_parse_boot_argn(const char *, void *, int) { return false; }
void IOLog(const char *format, ...) {
  char line[1024];
  va_list list;
  va_start(list, format);
  vsnprintf(line, sizeof line, format, list);
  va_end(list);
  output += line;
}
extern "C" {
IOReturn armcpu_spi_attach(uint32_t, bool, void (*f)(void *), void *, uint32_t *, uint64_t *) { if (!core.attach) return kIOReturnNotReady; handler = f; return 0; }
void native_adreno_gpu_interrupt(uint32_t) { native_adreno_fence_wake[1] = native_adreno_fence_wake[1] + 1; }
volatile uint64_t native_adreno_fence_wake[8];
volatile uint32_t native_adreno_io_coherent, native_adreno_cp_aperture[4], native_adreno_cp_check[6], native_adreno_mount_fail[4];
NativeAdrenoMetalDiag native_adreno_metal_diag;
NativeAdrenoClientRecord native_adreno_client_log[8];
NativeAdrenoClientText native_adreno_client_text[8];
void native_adreno_set_restart(NativeAdrenoRestart, void *) {}
IOReturn native_adreno_publish(NativeAdrenoVm *, NativeAdrenoSubmit *, NativeAdrenoRing *, const NativeAdrenoRingClock *, const NativeAdrenoTimer *,
                               const NativeAdrenoAbiDeviceInfo *, uint32_t, uint32_t) { return 0; }
IOService *native_adreno_accelerator_allocate(void) { return nullptr; }
unsigned native_adreno_accelerator_instance_size(void) { return 0; }
IOService *native_adreno_published_service(void) { return nullptr; }
OSReturn OSKextLoadKextWithIdentifier(const char *) { return -1; }
}

int main() {
  struct sigaction action = {};
  action.sa_sigaction = touch;
  action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &action, nullptr);
  gpuWindow.base = gpuRegisters;
  gmuWindow.base = gmuRegisters;
  smmuWindow.base = smmuRegisters;
  normal();
  interrupts();
  timeouts();
  quarantine();
  restarts();
  printf("%s：%u 项检查，%u 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
