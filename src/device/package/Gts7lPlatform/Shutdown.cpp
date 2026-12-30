// SPDX-License-Identifier: MIT
// 关机和重启。
//
// iPadOS 关机时先由 launchd 结束所有程序，再调用 reboot，由内核卸载各个卷，通知驱动，最后断电。
// 内核只给“通知驱动”以后设了期限（PEHaltRestart，30 秒后 panic）。前面任何一步停住，画面就停在转圈，只能按键强制复位。
//
// 最后一步只有一个执行者（gts7l_finish）：正常走完的关机、到了期限的计时线程、测试用的定时重启，谁先到谁做，后到的等着断电。
// 它先让健康日志停下，再让闪存不再接受请求、做完已经接受的、写回设备缓存，然后才切断电源。
//
// 数据卷卸载成功，才说明文件系统的最后一次提交已经完成。只有走完了 reboot、可写的卷都已卸载、闪存也正常收尾，才算完整的关机。
// 差了任何一样都写进重启记录，并且留着“下次进 recovery”的标记，让人先有机会查看。
//
// 计时从系统宣布关机（kern.willshutdown）开始。过了期限而且没有进展时，由计时线程收尾。
// 这不是正常的关机：先再同步一次，等闪存静下来；还在写就多等几轮，最多约两分半。电池快没电时只等一轮，免得在写入途中断电。
// 重启记录的 ended by 一行写明是谁收的尾，停在哪里，是不是因为电量。
// 正在卸载的卷不能再同步（vfs_busy 直接返回），所以不能等到期限才写，一开始就写，之后每 5 秒写一次。
// 同步可能停住，一律由另一个线程做，计时线程只看它有没有返回。
//
// 启动参数
//   gts7l-shutdown=<秒>     期限。默认 0：不设期限，也不同步，只记录时间
//   gts7l-shutdown-hold=1   只用于测试：一直打开数据卷里的一个文件，卸载因此停住
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>
#include "Shutdown.h"
#include "ShutdownLogic.h"
extern "C" {
#include <kern/thread_call.h>
#include <libkern/sysctl.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/vnode.h>
int         sync_internal (void);                        // 不返回结果
void        gts7l_gpu_stop (void);                       // package/Gts7lGpu
bool        gts7l_health_stop (unsigned milliseconds);   // package/Gts7lPower
int         gts7l_battery_supply (void);                  // 0 不知道，1 够用，2 快没电了
void        gts7l_power_off (bool halt, bool user, bool complete);
const char  *gts7l_ufs_close (unsigned milliseconds);    // package/Gts7lUfs
bool        gts7l_ufs_progress (uint64_t *commands, uint32_t *accepted);
void        gts7l_last_write (unsigned type, const char *cause, const char *problem, const char *volumes, bool panicked);  // LastLog.cpp
void        gts7l_cut_power (bool restart);              // Gts7lPlatform.cpp
void        gts7l_shutdown_start (void);
void        gts7l_shutdown_stage (int howto, const char *name);
void        gts7l_volume_released (mount_t mount, int error);
void        gts7l_volumes_left (int listed);
}

#define LOG(format, ...) IOLog ("Gts7lPlatform: " format "\n", ##__VA_ARGS__)

namespace {
uint32_t              finishing;           // 已经有人在做最后一步
const char *volatile  step = "starting";   // 最后一步做到哪里
uint32_t              syncsWanted, syncsDone;
const char            *unsettled;          // 期限到了以后还差什么
char                  forced[200];         // 期限到了时停在哪里，还有多少没有做完
bool                  limitPassed;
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

// 单独的线程：同步停住时，计时不受影响。到期限为止每 5 秒一次，之后要看系统自己还有没有进展，只在要求时再做一次
void keepSyncing (void *, wait_result_t)
{
  for (uint64_t last = 0; !__atomic_load_n (&finishing, __ATOMIC_SEQ_CST); IOSleep (100)) {
    const uint32_t  wanted = __atomic_load_n (&syncsWanted, __ATOMIC_SEQ_CST);
    const bool      due = !__atomic_load_n (&limitPassed, __ATOMIC_SEQ_CST) && milliseconds () - last >= 5000;
    if (!due && wanted == __atomic_load_n (&syncsDone, __ATOMIC_SEQ_CST)) { continue; }
    sync_internal ();
    last = milliseconds ();
    __atomic_store_n (&syncsDone, wanted, __ATOMIC_SEQ_CST);
  }
}

// 除了 devfs，可写的都算，不靠来源的名字判断
bool holdsData (mount_t mount) { return !vfs_isrdonly (mount) && strcmp (vfs_statfs (mount)->f_fstypename, "devfs") != 0; }

// 挂着的卷。停在文件系统自己的卸载函数里的卷，vfs_iterate 看不到，所以下结论时还要看 volumes 里内核逐个报告的结果
struct Volumes { unsigned total, writable; bool name; struct shutdown_count *record; };
uint64_t identity (mount_t mount) { const fsid_t  id = vfs_statfs (mount)->f_fsid; return static_cast<uint32_t> (id.val[0]) | static_cast<uint64_t> (static_cast<uint32_t> (id.val[1])) << 32; }
int countVolume (mount_t mount, void *result)
{
  auto        *volumes = static_cast<Volumes *> (result);
  const auto  *about = vfs_statfs (mount);
  volumes->total++;
  if (!holdsData (mount)) { return VFS_RETURNED; }
  volumes->writable++;
  if (volumes->record) { shutdown_count_add (volumes->record, identity (mount)); }
  if (volumes->name) { LOG ("%s (%s) is still mounted", about->f_mntonname, about->f_fstypename); }
  return VFS_RETURNED;
}
Volumes countVolumes (bool name, struct shutdown_count *record)
{
  Volumes  volumes = {0, 0, name, record};
  vfs_iterate (VFS_ITERATE_NOSKIP_UNMOUNT, countVolume, &volumes);
  return volumes;
}
struct shutdown_count  counted;              // 卷的编号在开始卸载时记下，released 和 listed 由内核报告

// 最后一步自己也停住时的紧急退路，不是正常的关机：数据没有确认写完，标记也没有清。正常情况下早就断电了
void overdue (thread_call_param_t restart, thread_call_param_t)
{
  uint64_t  commands;
  uint32_t  accepted;
  const bool  storage = gts7l_ufs_progress (&commands, &accepted);
  LOG ("EMERGENCY: the last step is stuck at: %s; storage %s, %u requests waiting; cutting the power although nothing is confirmed",
       step, storage ? "working" : "NOT working", accepted);
  gts7l_last_write (restart ? kPERestartCPU : kPEHaltCPU, "the emergency exit of the last step", step, stage ? stage : "not unmounted", false);
  gts7l_cut_power (restart != nullptr);
}

const char *const  missing[] = {"not settled", nullptr, "the last sync did not finish", "requests did not stop", "the storage stopped working"};
// 期限到了以后，等另一个线程再同步一次、闪存静下来
enum shutdown_settled settle ()
{
  uint64_t                commands;
  uint32_t                accepted;
  struct shutdown_settle  state;
  enum shutdown_settled   result = SHUTDOWN_WAIT;
  gts7l_ufs_progress (&commands, &accepted);
  shutdown_settle_begin (&state, milliseconds (), commands);
  __atomic_store_n (&limitPassed, true, __ATOMIC_SEQ_CST);
  const uint32_t  wanted = __atomic_add_fetch (&syncsWanted, 1, __ATOMIC_SEQ_CST);
  while (result == SHUTDOWN_WAIT && !__atomic_load_n (&finishing, __ATOMIC_SEQ_CST)) {
    IOSleep (100);
    const bool  storage = gts7l_ufs_progress (&commands, &accepted);
    result = shutdown_settle (&state, milliseconds (), commands, accepted, __atomic_load_n (&syncsDone, __ATOMIC_SEQ_CST) == wanted, storage);
  }
  unsettled = missing[result];
  LOG ("%s after %llu ms, %u requests waiting", unsettled ? unsettled : "synced once more and quiet", milliseconds () - state.began, accepted);
  return result;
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
  if (limit && kernel_thread_start (keepSyncing, nullptr, &thread) == KERN_SUCCESS) { thread_deallocate (thread); }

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
  static const char *const  supplies[] = {"; battery unknown", "", "; battery nearly empty"};
  int                       supply;
  bool                      more;
  unsigned                  rounds = 0;
  do {
    const enum shutdown_settled  result = settle ();
    supply = gts7l_battery_supply ();
    more = shutdown_wait_more (result, ++rounds, supply == 2);
  } while (more && !__atomic_load_n (&finishing, __ATOMIC_SEQ_CST));
  gts7l_ufs_progress (&commands, &accepted);
  snprintf (forced, sizeof (forced), "the time limit, %llu s after the shutdown began, stopped at: %s%s; %u of %u writable volumes unmounted, %u requests waiting",
            (milliseconds () - began) / 1000, stage ? stage : "stopping programs", supplies[supply], static_cast<unsigned> (__builtin_popcount (counted.released)), counted.before, accepted);
  if (__atomic_load_n (&finishing, __ATOMIC_SEQ_CST)) { return; }
  gts7l_gpu_stop ();
  gts7l_finish (restart ? kPERestartCPU : kPEHaltCPU, FINISH_LIMIT);
}
}

// 由补丁 shutdown.patch 在 reboot 的各个阶段调用
extern "C" void gts7l_shutdown_stage (int howto, const char *name)
{
  rebootHowto = howto;
  stage = name;
  stages = stages + 1;
  LOG ("shutdown: %s, howto 0x%x, %llu ms after it began", name, howto, began ? milliseconds () - began : 0);
  // 之后就没有地方可写了：把攒着的状态记录写完
  if (strcmp (name, "unmounting volumes") == 0) {
    gts7l_health_stop (1000);
    shutdown_count_begin (&counted);
    countVolumes (false, &counted);
  }
  if (strcmp (name, "unmounting the system volumes") == 0) { counted.listed = -1; }   // 要等最后这一轮的结果
}

// 由同一个补丁在 dounmount 里调用，文件系统刚刚给出卸载的结果
extern "C" void gts7l_volume_released (mount_t mount, int error)
{
  if (!stage || !holdsData (mount)) { return; }
  LOG ("%s: %s (%d)", vfs_statfs (mount)->f_mntonname, error ? "NOT unmounted" : "unmounted", error);
  if (!error) { shutdown_count_released (&counted, identity (mount)); }
}
// 每一轮卸载结束时调用，listed 是内核的列表里还有几个卷，包括正停在卸载里的
extern "C" void gts7l_volumes_left (int listed) { counted.listed = listed; }

extern "C" int gts7l_finish (unsigned type, enum finish_by by)
{
  static const char *const  names[] = {"the system", "the time limit", "autoreset"};
  const bool                restart = type == kPERestartCPU;
  if (__atomic_exchange_n (&finishing, 1, __ATOMIC_SEQ_CST)) {
    LOG ("%s: already being finished", names[by]);
    for (;;) { IOSleep (1000); }
  }
  LOG ("last step for a %s, asked by %s", restart ? "restart" : "power-off", names[by]);
  thread_call_t  late = thread_call_allocate (overdue, reinterpret_cast<thread_call_param_t> (static_cast<uintptr_t> (restart)));
  if (late != nullptr) {
    uint64_t  deadline;
    clock_interval_to_deadline (25, kSecondScale, &deadline);   // 比 PEHaltRestart 的 30 秒短，它到期会 panic，把关机变成重启
    thread_call_enter_delayed (late, deadline);
  }

  step = "the health log";
  if (!gts7l_health_stop (3000)) { LOG ("the health log is still being written"); }
  const char  *volumes = stage && by != FINISH_TEST ? stage : "in use";
  bool  unmounted = false;
  if (by == FINISH_SYSTEM) {
    static const char *const     words[] = {"unknown", "STILL MOUNTED", "unmounted"};
    const Volumes                now = countVolumes (true, nullptr);
    counted.total = now.total;
    counted.writable = now.writable;
    const enum shutdown_volumes  state = shutdown_volumes (&counted);
    LOG ("%u writable volumes before unmounting, %u unmounted, now %u of %u, %d in the list", counted.before,
         static_cast<unsigned> (__builtin_popcount (counted.released)), now.writable, now.total, counted.listed);
    volumes = words[state];
    unmounted = state == SHUTDOWN_UNMOUNTED;
  }
  step = "closing the storage";
  const char  *problem = gts7l_ufs_close (6000);
  if (!problem) { problem = unsettled; }
  if (problem) {
    // 已经不能再写任何东西。设备收到但还没写进闪存的部分，给它一点时间自己写完
    LOG ("UNFINISHED: %s; the file system goes back to its last complete state at the next start", problem);
    IOSleep (3000);
  }
  if (by != FINISH_TEST) { LOG ("%s: storage %s, volumes %s", unmounted && !problem ? "complete" : "INCOMPLETE, the recovery mark stays", problem ? problem : "written", volumes); }
  step = "the power chip";
  gts7l_power_off (!restart, by != FINISH_TEST, unmounted && !problem);
  step = "the last record";
  gts7l_last_write (type, by == FINISH_LIMIT ? forced : names[by], problem, volumes, false);
  gts7l_cut_power (restart);
  return -1;
}

extern "C" void gts7l_shutdown_start (void)
{
  thread_t  thread;
  if (kernel_thread_start (watch, nullptr, &thread) == KERN_SUCCESS) { thread_deallocate (thread); }
}
