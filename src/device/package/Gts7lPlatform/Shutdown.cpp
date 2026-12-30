// SPDX-License-Identifier: MIT
// 关机和重启。
//
// iPadOS 关机时先由 launchd 结束所有程序，再调用 reboot，由内核卸载各个卷，通知驱动，最后断电。
// 内核只给“通知驱动”以后设了期限（PEHaltRestart，30 秒后 panic）。前面任何一步停住，画面就停在转圈，只能按键强制复位。
//
// 最后一步只有一个执行者（gts7l_finish）：正常走完的关机、到了期限的计时线程、测试用的定时重启，谁先到谁做，后到的等着断电。
// 它先让健康日志停下，再让闪存不再接受请求、做完已经接受的、写回设备缓存，然后才切断电源。
//
// 计时从系统宣布关机（kern.willshutdown）开始。过了期限而且没有进展时，由计时线程收尾。
// 正在卸载的卷不能再同步（vfs_busy 直接返回），所以不能等到期限才写，一开始就写，之后每 5 秒写一次，到期限为止。
//
// 启动参数
//   gts7l-shutdown=<秒>     期限。默认 0：不设期限，也不同步，只记录时间
//   gts7l-shutdown-hold=1   只用于测试：一直打开数据卷里的一个文件，卸载因此停住
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>
#include "ShutdownLogic.h"
extern "C" {
#include <kern/thread_call.h>
#include <libkern/sysctl.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
int         sync_internal (void);                        // 最多等 5 秒。不返回结果，是否写完以 gts7l_ufs_close 为准
void        gts7l_gpu_stop (void);                       // package/Gts7lGpu
bool        gts7l_health_stop (unsigned milliseconds);   // package/Gts7lPower
void        gts7l_power_off (bool halt, bool user);
const char  *gts7l_ufs_close (unsigned milliseconds);    // package/Gts7lUfs
bool        gts7l_ufs_progress (uint64_t *commands, uint32_t *accepted);
void        gts7l_last_write (unsigned type, const char *problem, bool panicked);  // LastLog.cpp
void        gts7l_cut_power (bool restart);              // Gts7lPlatform.cpp
void        gts7l_shutdown_start (void);
void        gts7l_shutdown_stage (int howto, const char *name);
int         gts7l_finish (unsigned type, const char *who, bool user);
}

#define LOG(format, ...) IOLog ("Gts7lPlatform: " format "\n", ##__VA_ARGS__)

namespace {
uint32_t              finishing;           // 已经有人在做最后一步
const char *volatile  stage;               // reboot 走到哪里，没有调用时为空
volatile int          rebootHowto;
volatile uint32_t     stages;
volatile uint64_t     began;

uint64_t milliseconds ()
{
  uint64_t  nanoseconds;
  absolutetime_to_nanoseconds (mach_absolute_time (), &nanoseconds);
  return nanoseconds / NSEC_PER_MSEC;
}

bool shuttingDown ()
{
  int     value = 0;
  size_t  size  = sizeof (value);
  return stage != nullptr || (kernel_sysctlbyname ("kern.willshutdown", &value, &size, nullptr, 0) == 0 && value != 0);
}

void holdFile ()
{
  vnode_t  file = nullptr;
  while (vnode_open ("/private/var/gts7l-hold.txt", O_CREAT | FWRITE, 0644, VNODE_LOOKUP_NOFOLLOW, &file, vfs_context_kernel ())) { IOSleep (1000); }
  LOG ("test, keeping a file open so that the data volume cannot be unmounted");
}

// 单独的线程：同步停住时，计时不受影响。到期限为止：之后要看系统自己还有没有进展，这里的写入不能算
void keepSyncing (void *limit, wait_result_t)
{
  const uint64_t  end = began + reinterpret_cast<uintptr_t> (limit) * 1000;
  while (!__atomic_load_n (&finishing, __ATOMIC_SEQ_CST) && milliseconds () < end) {
    sync_internal ();
    IOSleep (5000);
  }
}

// 最后一步自己也停住时的退路。正常情况下早就断电了
void overdue (thread_call_param_t restart, thread_call_param_t)
{
  LOG ("the last step takes too long, cutting the power now");
  gts7l_cut_power (restart != nullptr);
}

void watch (void *, wait_result_t)
{
  unsigned  limit = 0, hold = 0;
  PE_parse_boot_argn ("gts7l-shutdown", &limit, sizeof (limit));
  if (limit > 3600) { limit = 3600; }
  if (PE_parse_boot_argn ("gts7l-shutdown-hold", &hold, sizeof (hold)) && hold) { holdFile (); }

  while (!shuttingDown ()) { IOSleep (500); }
  uint64_t               commands;
  uint32_t               accepted;
  struct shutdown_watch  timer;
  bool                   storage = gts7l_ufs_progress (&commands, &accepted);
  began = milliseconds ();
  LOG ("shutdown began at %llu ms, limit %u s", began, limit);
  shutdown_watch_begin (&timer, began, limit * 1000, commands + stages);
  thread_t  thread;
  if (limit && kernel_thread_start (keepSyncing, reinterpret_cast<void *> (static_cast<uintptr_t> (limit)), &thread) == KERN_SUCCESS) { thread_deallocate (thread); }

  for (unsigned round = 0;; round++) {
    const uint64_t  now = milliseconds ();
    storage = gts7l_ufs_progress (&commands, &accepted);
    if (round % 5 == 0) {
      LOG ("shutdown running for %llu ms, %s, %llu storage commands, %u requests waiting", now - began, stage ? stage : "stopping programs", commands, accepted);
    }
    if (shutdown_watch_expired (&timer, now, commands + stages, storage)) { break; }
    IOSleep (1000);
  }
  if (__atomic_load_n (&finishing, __ATOMIC_SEQ_CST)) { return; }

  const bool  restart = shutdown_restarts (stage != nullptr, rebootHowto);
  LOG ("shutdown not finished after %llu ms, stopped at: %s, last progress %llu ms ago, storage %s; will %s", milliseconds () - began,
       stage ? stage : "stopping programs", milliseconds () - timer.moved, storage ? "working" : "NOT working", restart ? "restart" : "power off");
  sync_internal ();
  // APFS 在后台提交：等到没有新的命令，最多 5 秒
  for (unsigned i = 0, quiet = 0; i < 50 && quiet < 10; i++) {
    const uint64_t  before = commands;
    IOSleep (100);
    gts7l_ufs_progress (&commands, &accepted);
    quiet = commands == before && !accepted ? quiet + 1 : 0;
  }
  if (__atomic_load_n (&finishing, __ATOMIC_SEQ_CST)) { return; }
  gts7l_gpu_stop ();
  gts7l_finish (restart ? kPERestartCPU : kPEHaltCPU, "the time limit", true);
}
}

// 由补丁 shutdown.patch 在 reboot 的各个阶段调用
extern "C" void gts7l_shutdown_stage (int howto, const char *name)
{
  rebootHowto = howto;
  stage = name;
  stages = stages + 1;
  LOG ("shutdown: %s, howto 0x%x, %llu ms after it began", name, howto, began ? milliseconds () - began : 0);
}

// user：是用户要的关机或重启。测试的定时重启传 false，下次开机仍进 recovery
extern "C" int gts7l_finish (unsigned type, const char *who, bool user)
{
  const bool  restart = type == kPERestartCPU;
  if (__atomic_exchange_n (&finishing, 1, __ATOMIC_SEQ_CST)) {
    LOG ("%s: already being finished", who);
    for (;;) { IOSleep (1000); }
  }
  LOG ("last step for a %s, asked by %s", restart ? "restart" : "power-off", who);
  thread_call_t  late = thread_call_allocate (overdue, reinterpret_cast<thread_call_param_t> (static_cast<uintptr_t> (restart)));
  if (late != nullptr) {
    uint64_t  deadline;
    clock_interval_to_deadline (25, kSecondScale, &deadline);   // 比 PEHaltRestart 的 30 秒短，它到期会 panic，把关机变成重启
    thread_call_enter_delayed (late, deadline);
  }

  if (!gts7l_health_stop (3000)) { LOG ("the health log is still being written"); }
  const char  *problem = gts7l_ufs_close (6000);
  if (problem) {
    // 已经不能再写任何东西。设备收到但还没写进闪存的部分，给它一点时间自己写完
    LOG ("UNFINISHED: %s; the file system goes back to its last complete state at the next start", problem);
    IOSleep (3000);
  }
  gts7l_power_off (!restart, user);
  gts7l_last_write (type, problem, false);
  gts7l_cut_power (restart);
  return -1;
}

extern "C" void gts7l_shutdown_start (void)
{
  thread_t  thread;
  if (kernel_thread_start (watch, nullptr, &thread) == KERN_SUCCESS) { thread_deallocate (thread); }
}
