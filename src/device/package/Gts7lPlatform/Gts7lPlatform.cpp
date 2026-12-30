// SPDX-License-Identifier: MIT
// SM-T870 的平台服务：给 AMFI 提供电源管理器服务，发布一份空的出厂信息，以及重启。
//
// 启动参数
//   gts7l-pmgr=1        发布 ApplePMGRNub
//   gts7l-syscfg=1      发布空的出厂信息
//   ps-hold=<物理地址>  PS_HOLD 寄存器，写 0 使电源芯片复位；不给时只用 PSCI
//   autoreset=<秒>      启动后经过这段时间就重启，用于无按键的测试
//   gts7l-watchdog=<秒> 整机卡死这么久就复位，见 Watchdog.cpp
//   gts7l-last=1        重启前把控制台日志写进闪存，见 LastLog.cpp
//
// 重启后进入哪个系统由 UEFI 写好的重启原因决定，见 src/uefi 的 ResetMark.c
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>
extern "C" {
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <kern/thread.h>
// osfmk/arm64/machine_routines.h 只对 Mach 内部公开这个函数
vm_offset_t ml_io_map (vm_offset_t physical, vm_size_t size);
// osfmk/kern/sched_prim.h
uint32_t qos_max_parallelism (int qos, uint64_t options);
#include <sys/proc.h>
#include <sys/signal.h>
void psignal (proc_t p, int signal);   // bsd/sys/signalvar.h
int sync_internal (void);              // bsd/vfs/vfs_syscalls.c，最多等 5 秒
}

static volatile uint32_t *psHold;

static uint64_t psci (uint64_t function)
{
  register uint64_t x0 __asm__ ("x0") = function;
  register uint64_t x1 __asm__ ("x1") = 0;
  register uint64_t x2 __asm__ ("x2") = 0;
  register uint64_t x3 __asm__ ("x3") = 0;
  __asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                    "x12", "x13", "x14", "x15", "x16", "x17", "memory");
  return x0;
}

// panic 时中断已关闭，只能直接数计数器
static void spin (unsigned milliseconds)
{
  const uint64_t frequency = __builtin_arm_rsr64 ("CNTFRQ_EL0");
  const uint64_t start = __builtin_arm_rsr64 ("CNTVCT_EL0");
  while (__builtin_arm_rsr64 ("CNTVCT_EL0") - start < frequency / 1000 * milliseconds) { __asm__ volatile ("isb"); }
}

extern "C" void gts7l_last_write (unsigned type, const char *problem, bool panicked);  // LastLog.cpp
extern "C" void gts7l_last_start (void);
extern "C" int gts7l_finish (unsigned type, const char *who, bool user);  // Shutdown.cpp

extern "C" void gts7l_watchdog_start (void);  // Watchdog.cpp
extern "C" void gts7l_watchdog_release (void);

// 只切断电源或复位，不管数据有没有写完。除了 panic，只能由 gts7l_finish 调用。
// 从这里起不再清看门狗：电源没有切断、平板停住时，还有机会由它复位
extern "C" void gts7l_cut_power (bool restart)
{
  gts7l_watchdog_release ();
  __asm__ volatile ("dsb sy");
  if (restart && psHold) {
    *psHold = 0;
    __asm__ volatile ("dsb sy");
    spin (2000);
  }
  for (int i = 0; i < 3; i++) {
    psci (restart ? 0x84000009 : 0x84000008);  // SYSTEM_RESET : SYSTEM_OFF
    spin (2000);
  }
}

static int haltRestart (unsigned int type)
{
  if (type == kPEPanicRestartCPU) {
    gts7l_last_write (type, nullptr, true);
    gts7l_cut_power (true);
    return -1;
  }
  return type == kPERestartCPU || type == kPEHaltCPU ? gts7l_finish (type, "the system", true) : 0;
}

extern "C" void gts7l_gpu_stop (void);  // package/Gts7lGpu

// 日志先攒在 logd 的内存里，隔几十秒才写盘。重启前让它退出一次：它退出时会写完，launchd 随后再启动它。
// 用单独的线程，卡住也不影响定时重启
static void saveLog (void *seconds, wait_result_t)
{
  const unsigned  before = 15, total = (unsigned)(uintptr_t)seconds;
  if (total <= before) { return; }
  IOSleep ((total - before) * 1000);
  for (int pid = 1; pid < 4096; pid++) {
    proc_t  p = proc_find (pid);
    char    name[33] = {};
    if (p == nullptr) { continue; }
    proc_name (pid, name, sizeof (name));
    if (strcmp (name, "logd") == 0) {
      IOLog ("Gts7lPlatform: saving the log\n");
      psignal (p, SIGTERM);
    }
    proc_rele (p);
  }
  IOSleep (5000);
  sync_internal ();
}

static void autoReset (thread_call_param_t, thread_call_param_t)
{
  IOLog ("Gts7lPlatform: autoreset\n");
  gts7l_gpu_stop ();
  gts7l_finish (kPERestartCPU, "autoreset", false);
}

// AMFI 等待 ApplePMGRNub 服务，然后读写它的 AON 寄存器。没有绑定 ApplePMGR 的 nub 读出 0xffffffff，
// 写入被忽略，这正是没有苹果电源管理器时应有的结果，因此直接发布一个原版对象，不伪造驱动。
static bool publishPowerManagerNub ()
{
  if (OSKextLoadKextWithIdentifier ("com.apple.driver.ApplePMGR") != kOSReturnSuccess) { return false; }
  IOService *platform = IOService::getPlatform ();
  OSObject *object = OSMetaClass::allocClassWithName ("ApplePMGRNub");
  IOService *nub = OSDynamicCast (IOService, object);
  if (!platform || !nub || !nub->init ()) {
    OSSafeReleaseNULL (object);
    return false;
  }
  nub->setName ("gts7l-pmgr");
  if (!nub->attach (platform)) {
    nub->release ();
    return false;
  }
  nub->registerService ();
  nub->release ();
  return true;
}

extern "C" unsigned int cpu_broadcast_xcall_simple (boolean_t self, void (*function)(void *), void *argument);
extern "C" int cpu_number (void);

// 上游 ArmCpu 的诊断变量，含义见 ArmCpu.cpp。step 为 7 表示核心已运行，fail 为 0 表示启动没有出错
extern "C" {
extern volatile uint32_t  armcpu_smp_requested, armcpu_smp_running, armcpu_smp_step[], armcpu_smp_fail[], armcpu_smp_mpidr[], armcpu_smp_seen_mpidr[];
extern volatile int32_t   armcpu_smp_psci_rc[];
extern volatile uint32_t  armcpu_core_timer[], armcpu_core_sgi[], armcpu_gic_boot[], armcpu_boot_mpidr;
extern volatile uint64_t  armcpu_ipi_sent, armcpu_ipi_interrupts;
void armcpu_gic_diag (uint64_t affinity, uint32_t *out);
}

static void LogCoreStartup (void)
{
  IOLog ("Gts7lPlatform: smp requested %u running %u, signals sent %llu taken %llu, boot mpidr 0x%x\n", armcpu_smp_requested,
         armcpu_smp_running, armcpu_ipi_sent, armcpu_ipi_interrupts, armcpu_boot_mpidr);
  IOLog ("Gts7lPlatform: gic igroupr0 %x isenabler0 %x ctlr %x typer %x igrpmodr0 %x pmr %x igrpen1 %x sre %x\n", armcpu_gic_boot[0], armcpu_gic_boot[1],
         armcpu_gic_boot[2], armcpu_gic_boot[3], armcpu_gic_boot[4], armcpu_gic_boot[5], armcpu_gic_boot[6], armcpu_gic_boot[7]);
  for (int i = 0; i < 8; i++) {
    uint32_t  gic[8];
    uint32_t  affinity = armcpu_smp_mpidr[i] != 0 ? armcpu_smp_mpidr[i] : armcpu_boot_mpidr;
    armcpu_gic_diag (affinity & 0xffffff, gic);
    IOLog ("Gts7lPlatform: cpu %d mpidr %x seen %x step %u fail %u psci %d timer %u signal %u, group %x enable %x pending %x mod %x waker %x prio %x\n", i,
           armcpu_smp_mpidr[i], armcpu_smp_seen_mpidr[i], armcpu_smp_step[i], armcpu_smp_fail[i], armcpu_smp_psci_rc[i],
           armcpu_core_timer[i], armcpu_core_sgi[i], gic[0], gic[1], gic[2], gic[3], gic[4], gic[6]);
  }
}

// 每个核心的型号和内存特性。TGran16（MMFR0 的 [23:20]）非 0 表示支持 16 KiB 页
struct CoreRegisters { uint64_t Midr, Mmfr0; };
static CoreRegisters  mCores[8];

static void ReadCore (void *)
{
  int cpu = cpu_number ();
  if ((cpu >= 0) && (cpu < 8)) {
    mCores[cpu] = { __builtin_arm_rsr64 ("MIDR_EL1"), __builtin_arm_rsr64 ("ID_AA64MMFR0_EL1") };
  }
}

// 苹果设备把序列号、地区等出厂信息存在 SysCfg 里，由同名的驱动提供给 MobileGestalt。
// 没有这个服务时，MobileGestaltHelper 每次查询都要持锁等待 5 秒以上，backboardd 等进程全排在后面，画面出不来。
// 这里发布一份条目数为 0 的 SysCfg，查询会立即得到“没有”。
class AppleDiagnosticDataAccessReadOnly : public IOService
{
  OSDeclareDefaultStructors (AppleDiagnosticDataAccessReadOnly)
};
OSDefineMetaClassAndStructors (AppleDiagnosticDataAccessReadOnly, IOService)

static bool publishFactoryData ()
{
  static const uint32_t header[6] = { 0x53436667, sizeof (header), sizeof (header), 1, 0, 0 };  // 标记、长度、上限、版本、大端、条目数
  auto    *service = new AppleDiagnosticDataAccessReadOnly;
  OSData  *data = OSData::withBytes (header, sizeof (header));
  bool    done = false;
  if ((service != nullptr) && (data != nullptr) && service->init () && service->attach (IOService::getResourceService ())) {
    service->setProperty ("AppleDiagnosticDataSysCfg", data);
    service->registerService ();
    done = true;
  }
  OSSafeReleaseNULL (data);
  OSSafeReleaseNULL (service);
  return done;
}

extern "C" void gts7l_cpufreq_log (void);  // CpuFrequency.cpp
extern "C" void gts7l_performance_start (void);  // Performance.cpp

// 在单独的线程里等其他核心都启动，不影响自动重启
static void LogCores (void *, wait_result_t)
{
  // 后面的调频和分配线程都要知道有哪些核心。等另外 7 个都启动，最多 10 秒
  for (unsigned waited = 0; waited < 10000 && armcpu_smp_running < 7; waited += 100) { IOSleep (100); }
  LogCoreStartup ();
  gts7l_cpufreq_log ();
  cpu_broadcast_xcall_simple (TRUE, ReadCore, nullptr);
  // 为 0 时线程池不会派出任何线程，通常是设备树里缺少 unixnu,cluster-type
  IOLog ("Gts7lPlatform: thread pool width %u background, %u default\n", qos_max_parallelism (2, 1), qos_max_parallelism (4, 1));
  for (int i = 0; i < 8; i++) {
    IOLog ("Gts7lPlatform: cpu %d midr 0x%llx mmfr0 0x%llx, 16K pages %s\n", i, mCores[i].Midr, mCores[i].Mmfr0,
           mCores[i].Midr == 0 ? "unknown (core not running)" : ((mCores[i].Mmfr0 >> 20) & 15) != 0 ? "yes" : "no");
  }
  gts7l_performance_start ();
}

extern "C" void gts7l_trace_start (void);  // SyscallTrace.cpp
extern "C" void gts7l_stuck_start (void);
extern "C" void gts7l_top_start (void);  // SyscallTrace.cpp
extern "C" void gts7l_swap_start (void);  // SwapFile.cpp
extern "C" void gts7l_shutdown_start (void);  // Shutdown.cpp
extern "C" void gts7l_cpufreq_start (void);  // CpuFrequency.cpp
extern "C" void gts7l_ufs_start (void);  // package/Gts7lUfs
extern "C" void gts7l_touch_start (void);  // package/Gts7lTouch
extern "C" void gts7l_gpu_start (void);  // package/Gts7lGpu
extern "C" void gts7l_power_start (void);  // package/Gts7lPower
extern "C" void gts7l_pcie_start (void);  // package/Gts7lPcie
extern "C" void gts7l_network_start (void);  // package/Gts7lWifi
extern "C" void gts7l_wifi_start (void);
extern "C" void gts7l_bluetooth_start (void);  // package/Gts7lBluetooth
extern "C" void gts7l_dsp_start (void);  // package/Gts7lDsp
extern "C" void gts7l_pen_start (void);  // package/Gts7lPen
extern "C" void gts7l_motion_start (void);  // package/Gts7lMotion
extern "C" void gts7l_audio_start (void);  // package/Gts7lAudio
extern "C" void gts7l_camera_start (void);  // package/Gts7lCamera

// 几个驱动各自在系统的 SMMU 里登记一项，同时进行会选中同一个空位
static bool smmuBusy;
extern "C" void gts7l_smmu_lock (void) { while (__atomic_test_and_set (&smmuBusy, __ATOMIC_ACQUIRE)) { IOSleep (1); } }
extern "C" void gts7l_smmu_unlock (void) { __atomic_clear (&smmuBusy, __ATOMIC_RELEASE); }

// GCC 的 0x152008 和 0x152010：每一位代表应用处理器需要一个时钟。I2C 和 PCIe 各占几位，会同时改它
static IOSimpleLock *voteLock;
static volatile uint32_t *votes;

static void addVote (volatile uint32_t *where, uint32_t bits)
{
  const IOInterruptState state = IOSimpleLockLockDisableInterrupt (voteLock);
  *where = *where | bits;
  __asm__ volatile ("dsb sy");
  IOSimpleLockUnlockEnableInterrupt (voteLock, state);
}
extern "C" void gts7l_clock_vote (uint32_t bits) { addVote (votes, bits); }
extern "C" void gts7l_clock_vote_second (uint32_t bits) { addVote (votes + 2, bits); }  // 0x152010，QUP 2 号组的时钟

// 会接触新硬件的驱动可以推迟启动：万一整机停住，同一次启动里前面的测试已经有结果了
static void startLate (void *seconds, wait_result_t)
{
  IOSleep ((unsigned)(uintptr_t)seconds * 1000);
  IOLog ("Gts7lPlatform: starting the late drivers\n");
  gts7l_pen_start ();
  gts7l_audio_start ();
}

extern "C" void gts7l_platform_start (void)
{
  constexpr vm_offset_t voteRegister = 0x152008;
  voteLock = IOSimpleLockAlloc ();
  votes = reinterpret_cast<volatile uint32_t *> (ml_io_map (voteRegister & ~PAGE_MASK, PAGE_SIZE) + (voteRegister & PAGE_MASK));

  unsigned value = 0;
  if (PE_parse_boot_argn ("ps-hold", &value, sizeof (value)) && value) {
    psHold = reinterpret_cast<volatile uint32_t *> (ml_io_map (value & ~PAGE_MASK, PAGE_SIZE) + (value & PAGE_MASK));
  }
  PE_halt_restart = haltRestart;

  unsigned seconds = 0;
  if (PE_parse_boot_argn ("autoreset", &seconds, sizeof (seconds)) && seconds) {
    uint64_t deadline;
    clock_interval_to_deadline (seconds, kSecondScale, &deadline);
    thread_call_enter_delayed (thread_call_allocate (autoReset, nullptr), deadline);
    thread_t  saver;
    if (kernel_thread_start (saveLog, (void *)(uintptr_t)seconds, &saver) == KERN_SUCCESS) { thread_deallocate (saver); }
  }
  IOLog ("Gts7lPlatform: ps-hold 0x%x, autoreset %u s\n", psHold ? value : 0, seconds);

  gts7l_watchdog_start ();   // 在任何驱动之前

  unsigned pmgr = 0;
  if (PE_parse_boot_argn ("gts7l-pmgr", &pmgr, sizeof (pmgr)) && pmgr) {
    IOLog ("Gts7lPlatform: ApplePMGRNub %s\n", publishPowerManagerNub () ? "published" : "FAILED");
  }

  unsigned factory = 0;
  if (PE_parse_boot_argn ("gts7l-syscfg", &factory, sizeof (factory)) && factory) {
    IOLog ("Gts7lPlatform: factory data %s\n", publishFactoryData () ? "published" : "FAILED");
  }

  gts7l_cpufreq_start ();
  gts7l_trace_start ();
  gts7l_stuck_start ();
  gts7l_top_start ();
  gts7l_swap_start ();
  gts7l_shutdown_start ();

  thread_t  thread;
  if (kernel_thread_start (LogCores, nullptr, &thread) == KERN_SUCCESS) {
    thread_deallocate (thread);
  }

  gts7l_power_start ();
  gts7l_ufs_start ();
  gts7l_last_start ();
  gts7l_touch_start ();
  gts7l_gpu_start ();
  gts7l_pcie_start ();
  gts7l_network_start ();
  gts7l_wifi_start ();
  gts7l_bluetooth_start ();
  gts7l_dsp_start ();
  gts7l_motion_start ();
  unsigned late = 0;
  thread_t  latecomer;
  if (PE_parse_boot_argn ("gts7l-late", &late, sizeof (late)) && late) {
    if (kernel_thread_start (startLate, (void *)(uintptr_t)late, &latecomer) == KERN_SUCCESS) { thread_deallocate (latecomer); }
  } else {
    gts7l_pen_start ();
    gts7l_audio_start ();
  }
  gts7l_camera_start ();
}
