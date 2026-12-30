// SPDX-License-Identifier: MIT
// 关机和重启的期限。
//
// iPadOS 关机时先由 launchd 结束所有程序，再调用 reboot，由内核卸载各个卷，通知驱动，断电。
// 内核只给“通知驱动”以后设了期限（PEHaltRestart，30 秒后 panic）。前面任何一步停住，画面就停在转圈，只能按键强制复位。
// 这里从系统宣布关机（kern.willshutdown）开始计时，到时先写完磁盘，再直接断电。
//
// 正在卸载的卷不能再同步（vfs_busy 直接返回），所以不能等到期限才写，一开始就写，之后每 5 秒写一次。
// 到期时不知道用户选的是关机还是重启，一律断电：想关机时却自己重新启动，比想重启时要多按一次电源键更糟。
//
// 启动参数
//   gts7l-shutdown=<秒>     期限。默认 0：不设期限，也不同步，只记录时间
//   gts7l-shutdown-hold=1   只用于测试：一直打开数据卷里的一个文件，卸载因此停住
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>
extern "C" {
#include <libkern/sysctl.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
int   sync_internal (void);  // 最多等 5 秒
void  gts7l_gpu_stop (void);  // package/Gts7lGpu
void  gts7l_shutdown_start (void);
}

namespace {
bool shuttingDown ()
{
  int     value = 0;
  size_t  size  = sizeof (value);
  return kernel_sysctlbyname ("kern.willshutdown", &value, &size, nullptr, 0) == 0 && value != 0;
}

void holdFile ()
{
  vnode_t  file = nullptr;
  while (vnode_open ("/private/var/gts7l-hold.txt", O_CREAT | FWRITE, 0644, VNODE_LOOKUP_NOFOLLOW, &file, vfs_context_kernel ())) { IOSleep (1000); }
  IOLog ("Gts7lPlatform: test, keeping a file open so that the data volume cannot be unmounted\n");
}

uint64_t milliseconds ()
{
  uint64_t  nanoseconds;
  absolutetime_to_nanoseconds (mach_absolute_time (), &nanoseconds);
  return nanoseconds / NSEC_PER_MSEC;
}

void watch (void *, wait_result_t)
{
  unsigned  limit = 0, hold = 0;
  PE_parse_boot_argn ("gts7l-shutdown", &limit, sizeof (limit));
  if (PE_parse_boot_argn ("gts7l-shutdown-hold", &hold, sizeof (hold)) && hold) { holdFile (); }

  while (!shuttingDown ()) { IOSleep (500); }
  const uint64_t  began = milliseconds ();
  IOLog ("Gts7lPlatform: shutdown began at %llu ms, limit %u s\n", began, limit);
  while (!limit || milliseconds () - began < limit * 1000ull) {
    if (limit) { sync_internal (); }
    IOLog ("Gts7lPlatform: shutdown running for %llu ms\n", milliseconds () - began);
    IOSleep (5000);
  }

  IOLog ("Gts7lPlatform: shutdown not finished after %u s, powering off\n", limit);
  sync_internal ();
  IOSleep (2000);  // APFS 在后台提交
  gts7l_gpu_stop ();
  PE_halt_restart (kPEHaltCPU);
}
}

extern "C" void gts7l_shutdown_start (void)
{
  thread_t  thread;
  if (kernel_thread_start (watch, nullptr, &thread) == KERN_SUCCESS) { thread_deallocate (thread); }
}
