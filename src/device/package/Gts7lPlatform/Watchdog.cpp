// SPDX-License-Identifier: MIT
// 硬件看门狗：整机卡死时让平板自己重启，回到 TWRP，不需要按键。
//
// 设备树 qcom,wdt@17c10000，寄存器见 Linux 的 qcom-wdt.c。引导程序启动系统时它是开着的，由我们的 UEFI 关掉。
// 这里重新打开，每 5 秒清零一次；内核停住、没有人清零时，它到时间就复位整个芯片。
//
// 启动参数
//   gts7l-watchdog=<秒>       最多 30；0 或没有时不打开
//   gts7l-watchdog-stop=<秒>  过这么久就故意不再清零，用来检查它真的会复位
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include "../Common/Registers.h"

namespace {
constexpr uint64_t watchdogBase = 0x17c10000;
constexpr unsigned ticksPerSecond = 32765, longest = 30;          // 计数器只有 20 位
enum : unsigned { Restart = 0x04, Enable = 0x08, Status = 0x0c, WarnTime = 0x10, ResetTime = 0x14 };
Registers watchdog;
bool released;

// 模拟器里没有这些寄存器。这里要赶在其他驱动之前打开，等不了设备树的匹配，所以看处理器型号：
// SM8250 的小核（Kryo 585 Silver）和大核（Cortex-A77）
bool knownCore() {
  const auto id = static_cast<uint32_t>(__builtin_arm_rsr64("MIDR_EL1"));
  return id == 0x51df805e || id == 0x411fd0d0;
}
void keepAlive(void *, wait_result_t) {
  unsigned stop = 0;
  PE_parse_boot_argn("gts7l-watchdog-stop", &stop, sizeof stop);
  for (unsigned passed = 0; !stop || passed < stop; passed += 5) {
    if (__atomic_load_n(&released, __ATOMIC_RELAXED)) return;
    watchdog.write(Restart, 1);
    IOSleep(5000);
  }
  IOLog("Gts7lPlatform: watchdog left alone after %u s, a reset should follow\n", stop);
}
}  // namespace

// 切断电源之前调用：从此不再清零
extern "C" void gts7l_watchdog_release(void) { __atomic_store_n(&released, true, __ATOMIC_RELAXED); }

extern "C" void gts7l_watchdog_start(void) {
  unsigned seconds = 0;
  if (!PE_parse_boot_argn("gts7l-watchdog", &seconds, sizeof seconds) || !seconds) return;
  if (seconds > longest) seconds = longest;
  if (seconds < 15) seconds = 15;
  if (!knownCore() || !watchdog.adopt(mapPhysical(watchdogBase, 0x1000, 0))) { IOLog("Gts7lPlatform: no watchdog\n"); return; }
  const uint32_t before = watchdog.read(Enable), status = watchdog.read(Status);
  thread_t thread;
  // 先有清零的线程才打开，否则一定会复位
  if (kernel_thread_start(keepAlive, nullptr, &thread) != KERN_SUCCESS) return;
  thread_deallocate(thread);
  watchdog.write(Enable, 0);
  watchdog.write(Restart, 1);
  watchdog.write(WarnTime, seconds * ticksPerSecond);
  watchdog.write(ResetTime, seconds * ticksPerSecond);
  watchdog.write(Enable, 1);
  IOLog("Gts7lPlatform: watchdog %u s, enabled %x, was %x, status %x\n", seconds, watchdog.read(Enable), before, status);
}
