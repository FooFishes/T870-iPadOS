// 系统调用跟踪，用来判断用户程序停在哪里。
//
// 启动参数 gts7l-trace=N：记录进程号不大于 N 的进程的 BSD 系统调用。没有或为 0 时不记录。
// 每次调用在进入和返回时各记一行；停住的调用只有进入的一行。
//
// 启动参数 gts7l-paths=程序名:文字：记录这个程序对路径里含这段文字的文件做的调用和结果，每次一行，
// getattrlist 还列出请求的属性和返回内容的开头。用来弄清系统对某个文件的判断。
// 紧接着的 FROM 行是调用者的用户态调用栈，用 src/system/stuck.py 换成函数名。
//
// 不需要启动参数：程序自己中止（abort）时，把原因记进日志。系统的崩溃报告只写「abort() called」，没有异常的文字。
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
extern "C" {
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/systm.h>

void gts7l_trace_syscall (int done, int code, const void *arguments, long long result, const uint64_t *caller);
unsigned int  gts7l_tracing;   // 有一项跟踪打开。系统调用的入口先看它，见 patches/xnu/syscall-trace.patch
}

static const int  mFrameCount = 28;
static unsigned   mLastPid;
static char      mPathWatch[128];   // 程序名，后面紧跟文字，以 0 隔开
static size_t    mPathText;         // 文字的位置，0 表示不记录

// 返回第几个参数是路径，没有时返回 -1
static int pathArgument (int code)
{
  switch (code) {
    case 5: case 398:             // open
    case 9: case 10: case 33: case 58: case 59: case 136: case 137: case 157:  // link unlink access readlink execve mkdir rmdir statfs
    case 188: case 190: case 338: case 340: case 345:  // stat lstat stat64 lstat64 statfs64
    case 220: case 234: case 244:  // getattrlist getxattr posix_spawn
      return 0;
    case 167:                      // mount(type, path, ...)
    case 463: case 464: case 466: case 470:  // openat faccessat fstatat64
      return 1;
    default:
      return -1;
  }
}

// caller 依次是进入内核时的 pc、lr 和 fp；返回取到的地址个数
static int UserFrames (const uint64_t *caller, uint64_t *frames)
{
  int  count = 0;
  frames[count++] = caller[0];
  frames[count++] = caller[1];
  // 帧里依次是上一帧的地址和返回地址
  uint64_t  frame[2], fp = caller[2];
  while ((count < mFrameCount) && (fp != 0) && ((fp & 7) == 0) && (copyin (fp, frame, sizeof (frame)) == 0) && (frame[1] != 0)) {
    frames[count++] = frame[1];
    if (frame[0] <= fp) { break; }
    fp = frame[0];
  }
  return count;
}

static void PrintFrames (char *text, size_t size, const uint64_t *frames, int count)
{
  int  used = 0;
  for (int k = 0; k < count; k++) { used += scnprintf (text + used, size - used, " %llx", frames[k]); }
}

static void TracePath (int code, const uint64_t *a, long long result, const uint64_t *caller)
{
  char       name[33] = {}, text[256] = {}, extra[560] = {};
  size_t     length = 0;
  const int  path = pathArgument (code);
  if (path < 0) { return; }
  proc_selfname (name, sizeof (name));
  if ((strcmp (name, mPathWatch) != 0) || (copyinstr (a[path], text, sizeof (text), &length) != 0) ||
      (strnstr (text, &mPathWatch[mPathText], sizeof (text)) == nullptr)) {
    return;
  }
  if (code == 220) {
    uint32_t  wanted[6] = {}, got[52] = {};
    const bool  readable = copyin (a[1], wanted, sizeof (wanted)) == 0;
    int         used = snprintf (extra, sizeof (extra), " want%s %x %x %x %x %x:", readable ? "" : " ?", wanted[1], wanted[2], wanted[3], wanted[4], wanted[5]);
    if ((result >= 0) && (copyin (a[2], got, a[3] < sizeof (got) ? a[3] : sizeof (got)) == 0)) {
      for (uint32_t i = 0; (i < sizeof (got) / 4) && (i < got[0] / 4) && (used < (int)sizeof (extra) - 10); i++) {
        used += snprintf (extra + used, sizeof (extra) - used, " %x", got[i]);
      }
    }
  }
  IOLog ("PATH %s %d(%llx, %llx, %llx, %llx) %s = %lld%s\n", name, code, a[0], a[1], a[2], a[3], text, result, extra);
  uint64_t  frames[mFrameCount];
  PrintFrames (extra, sizeof (extra), frames, UserFrames (caller, frames));
  IOLog ("FROM %s[%d:0] %d(%llx, %llx, %llx, %llx) 0s:%s\n", name, proc_selfpid (), code, a[0], a[1], a[2], a[3], extra);
}

// 程序中止之前，系统库把原因的地址写在自己的 __crash_info 段里：第一个 8 字节是版本，第二个是文字的地址。
// 下面的地址都取自 iPadOS 17.7.11（21H461）的系统库缓存，用 src/system/dsc.py 查到。缓存每次开机装在不同的位置，
// 由中止时所在的函数 __pthread_kill 算出差多少；差值不是整页，或者版本不对，说明系统换了，就不读
static void AbortReason (const uint64_t *caller)
{
  static const uint64_t  killReturn = 0x1cb78af74, page = 0x4000, version = 5;
  static const uint64_t  notes[] = {0x1ed77b650, 0x1efb39768, 0x1ed9e7968};   // CoreFoundation（异常）、libc++abi、libsystem_c（assert）
  static uint32_t        lines;
  const uint64_t         slide = caller[0] - killReturn;
  if ((slide % page != 0) || (slide >> 32 != 0)) { return; }
  for (uint64_t at : notes) {
    uint64_t  note[2] = {};
    char      name[33] = {}, text[512] = {};
    size_t    length = 0;
    if ((copyin (at + slide, note, sizeof (note)) != 0) || (note[0] != version) || (note[1] == 0)) { continue; }
    const int  error = copyinstr (note[1], text, sizeof (text), &length);
    if ((error != 0) && (error != ENAMETOOLONG)) { continue; }
    text[sizeof (text) - 1] = 0;
    for (char *c = text; *c != 0; c++) { if (*c == '\n') { *c = ' '; } }
    proc_selfname (name, sizeof (name));
    // 有的后台程序会不停地重新启动又中止，所以限制行数
    if (__atomic_add_fetch (&lines, 1, __ATOMIC_RELAXED) <= 60) { IOLog ("ABORT %s[%d]: %s\n", name, proc_selfpid (), text); }
    return;
  }
}

extern "C" void gts7l_trace_syscall (int done, int code, const void *arguments, long long result, const uint64_t *caller)
{
  // 328 是 __pthread_kill(线程, 信号)，信号 6 是 SIGABRT
  if ((code == 328) && !done && (static_cast<const uint64_t *> (arguments)[1] == 6)) { AbortReason (caller); }
  if ((mPathText != 0) && done) { TracePath (code, static_cast<const uint64_t *> (arguments), result, caller); }
  int pid = proc_selfpid ();
  if ((mLastPid == 0) || (pid <= 0) || ((unsigned)pid > mLastPid)) {
    return;
  }

  auto  *a = static_cast<const uint64_t *> (arguments);
  if (done) {
    IOLog ("T%d %d = %lld\n", pid, code, result);
    return;
  }

  char    text[256] = {};
  size_t  length = 0;
  int     path = pathArgument (code);
  int     error = 0;
  if (path >= 0) {
    error = copyinstr (a[path], text, sizeof (text), &length);
  } else if ((code == 4) || (code == 397)) {
    // write 的内容往往就是错误信息
    error = copyin (a[1], text, a[2] < sizeof (text) - 1 ? a[2] : sizeof (text) - 1);
  } else if (code == 521) {
    error = copyinstr (a[4], text, sizeof (text), &length);  // abort_with_payload 的原因
  }

  text[sizeof (text) - 1] = 0;
  IOLog ("T%d %d(%llx, %llx, %llx, %llx) %s\n", pid, code, a[0], a[1], a[2], a[3], (error != 0) && (error != ENAMETOOLONG) ? "<unreadable>" : text);
}

extern "C" void gts7l_trace_start (void)
{
  PE_parse_boot_argn ("gts7l-trace", &mLastPid, sizeof (mLastPid));
  char  *colon = PE_parse_boot_argn ("gts7l-paths", mPathWatch, sizeof (mPathWatch)) ? strchr (mPathWatch, ':') : nullptr;
  if ((colon != nullptr) && (colon[1] != 0)) {
    *colon = 0;
    mPathText = (size_t)(colon + 1 - mPathWatch);
  }
  if ((mLastPid != 0) || (mPathText != 0)) { gts7l_tracing = 1; }
}

// ---- 停住的线程 ----
//
// 启动参数 gts7l-stuck=名称[/名称...]：对这些程序，记录每个线程最近一次进入内核时的位置和用户态调用栈，
// 停在同一处满 10、30、90、270 秒时各报告一次，满 30 秒时还列出同一进程的所有线程（THREAD 行）。
// 编号为正是 BSD 系统调用，为负是 Mach 陷入。
// 有些 Mach 陷入不经过返回处，所以线程也可能是在用户态运行；调用栈是进入内核那一刻的。
extern "C" {
#include <kern/clock.h>
#include <kern/thread.h>
uint64_t thread_tid (thread_t thread);
void gts7l_stuck_enter (int code, const uint64_t *arguments, const uint64_t *caller);
void gts7l_stuck_exit (void);
}

struct Waiting {
  uint64_t  Thread, Since, Arguments[4], Frames[mFrameCount];
  int       Code, Pid, Count;
  unsigned  Next;         // 下一次报告的时间，秒
  bool      Inside;
  char      Name[33];
};
static char       mNames[128];
static Waiting    *mWaiting;
static const int  mWaitingCount = 512;

static bool isWatched (const char *name)
{
  const size_t  length = strlen (name);
  for (const char *at = mNames; *at != 0;) {
    const char    *end = strchr (at, '/');
    const size_t  size = end != nullptr ? (size_t)(end - at) : strlen (at);
    if ((size == length) && (strncmp (at, name, size) == 0)) {
      return true;
    }
    at += size + (end != nullptr ? 1 : 0);
  }
  return false;
}

static Waiting *findWaiting (uint64_t thread, bool create)
{
  for (int i = 0; i < mWaitingCount; i++) {
    uint64_t  owner = __atomic_load_n (&mWaiting[i].Thread, __ATOMIC_RELAXED);
    if (owner == thread) { return &mWaiting[i]; }
    if (owner == 0) {
      if (!create) { return nullptr; }
      if (__atomic_compare_exchange_n (&mWaiting[i].Thread, &owner, thread, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) { return &mWaiting[i]; }
    }
  }
  return nullptr;
}

extern "C" void gts7l_stuck_enter (int code, const uint64_t *arguments, const uint64_t *caller)
{
  if (mWaiting == nullptr) { return; }
  char  name[33] = {};
  proc_selfname (name, sizeof (name));
  if (!isWatched (name)) { return; }
  Waiting  *w = findWaiting (thread_tid (current_thread ()), true);
  if (w == nullptr) { return; }
  w->Inside = false;
  __atomic_thread_fence (__ATOMIC_RELEASE);
  w->Code = code;
  w->Pid = proc_selfpid ();
  w->Next = 10;
  strlcpy (w->Name, name, sizeof (w->Name));
  memcpy (w->Arguments, arguments, sizeof (w->Arguments));
  w->Count = UserFrames (caller, w->Frames);
  w->Since = mach_absolute_time ();
  __atomic_store_n (&w->Inside, true, __ATOMIC_RELEASE);
}

extern "C" void gts7l_stuck_exit (void)
{
  if (mWaiting == nullptr) { return; }
  Waiting  *w = findWaiting (thread_tid (current_thread ()), false);
  if (w != nullptr) { w->Inside = false; }
}

static uint64_t PrintWaiting (const char *kind, const Waiting *w)
{
  uint64_t  elapsed;
  char      text[mFrameCount * 18 + 1] = {};
  absolutetime_to_nanoseconds (mach_absolute_time () - w->Since, &elapsed);
  PrintFrames (text, sizeof (text), w->Frames, w->Count);
  IOLog ("%s %s[%d:%llx] %d(%llx, %llx, %llx, %llx) %llus:%s\n", kind, w->Name, w->Pid, w->Thread, w->Code, w->Arguments[0], w->Arguments[1],
         w->Arguments[2], w->Arguments[3], elapsed / NSEC_PER_SEC, text);
  return elapsed;
}

static void ReportWaiting (void *, wait_result_t)
{
  int  listed = 0;   // 已经列过所有线程的进程
  for (;;) {
    IOSleep (5000);
    for (int i = 0; (i < mWaitingCount) && (mWaiting[i].Thread != 0); i++) {
      Waiting   *w = &mWaiting[i];
      uint64_t  elapsed;
      absolutetime_to_nanoseconds (mach_absolute_time () - w->Since, &elapsed);
      // 361 和 368 是线程退出和空闲的工作线程；主线程等在消息循环里也很常见，所以列线程时看的是信号量和锁
      if (!w->Inside || (w->Code == 361) || (w->Code == 368) || (elapsed < w->Next * NSEC_PER_SEC)) { continue; }
      PrintWaiting ("STUCK", w);
      if ((w->Next == 30) && (w->Code != -47) && (w->Pid != listed)) {
        listed = w->Pid;
        for (int k = 0; (k < mWaitingCount) && (mWaiting[k].Thread != 0); k++) {
          if (mWaiting[k].Pid == listed) { PrintWaiting (mWaiting[k].Inside ? "THREAD in" : "THREAD out", &mWaiting[k]); }
        }
      }
      w->Next *= 3;
    }
  }
}

extern "C" void gts7l_stuck_start (void)
{
  if (!PE_parse_boot_argn ("gts7l-stuck", mNames, sizeof (mNames)) || (mNames[0] == 0)) { return; }
  thread_t  thread;
  mWaiting = static_cast<Waiting *> (IOMallocZero (sizeof (Waiting) * mWaitingCount));
  if ((mWaiting != nullptr) && (kernel_thread_start (ReportWaiting, nullptr, &thread) == KERN_SUCCESS)) {
    thread_deallocate (thread);
    gts7l_tracing = 1;
    IOLog ("Gts7lPlatform: watching %s\n", mNames);
  }
}

// ---- 谁在用 CPU ----
//
// 启动参数 gts7l-top=N：每 N 秒报告一次这段时间里占用 CPU 最多的 8 个进程（100% 是一个核心），
// 写成“用户态+内核态”，后面是缺页次数。进程号 0 是内核自己的线程。
extern "C" {
#include <sys/proc_info.h>
task_t proc_task (proc_t p);
extern unsigned int  vm_page_free_count, vm_page_active_count, vm_page_inactive_count, vm_page_wire_count, vm_page_speculative_count, vm_page_pageable_external_count;
extern int           vm_num_swap_files;
extern int64_t       compressor_bytes_used;
extern uint64_t      c_segment_input_bytes;
void fill_taskprocinfo (task_t task, struct proc_taskinfo *info);   // 参数类型在内核里叫 proc_taskinfo_internal，布局相同
}

struct Usage {
  uint64_t  User, System;
  int       Faults;
};
static unsigned  mTopSeconds;

static void ReportUsage (void *, wait_result_t)
{
  static const int  pids = 2048, rows = 8;
  Usage  *last = static_cast<Usage *> (IOMallocZero (sizeof (Usage) * pids));
  if (last == nullptr) { return; }
  for (uint64_t before = mach_absolute_time ();;) {
    IOSleep (mTopSeconds * 1000);
    struct { Usage Used; int Pid; char Name[33]; } top[rows] = {};
    uint64_t  now = mach_absolute_time (), elapsed = now - before, sum = 0;
    before = now;
    for (int pid = 0; pid < pids; pid++) {
      proc_taskinfo  info = {};
      proc_t         p = proc_find (pid);
      if (p == nullptr) { last[pid] = {}; continue; }
      if (task_t task = proc_task (p)) {
        fill_taskprocinfo (task, &info);
        Usage  total = {info.pti_total_user, info.pti_total_system, info.pti_faults};
        // 进程号换了主人时累计值会变小，从头算起
        if (total.User + total.System < last[pid].User + last[pid].System) { last[pid] = {}; }
        Usage  used = {total.User - last[pid].User, total.System - last[pid].System, total.Faults - last[pid].Faults};
        last[pid] = total;
        sum += used.User + used.System;
        int  at = rows;
        while ((at > 0) && (used.User + used.System > top[at - 1].Used.User + top[at - 1].Used.System)) { at--; }
        if (at < rows) {
          memmove (&top[at + 1], &top[at], sizeof (top[0]) * (rows - 1 - at));
          top[at].Used = used;
          top[at].Pid = pid;
          proc_name (pid, top[at].Name, sizeof (top[at].Name));
        }
      }
      proc_rele (p);
    }
    char  text[512] = {};
    int   used = 0;
    for (auto &row : top) {
      if (row.Used.User + row.Used.System == 0) { break; }
      used += scnprintf (text + used, sizeof (text) - used, " %s[%d] %llu+%llu%%/%d", row.Name, row.Pid, row.Used.User * 100 / elapsed,
                         row.Used.System * 100 / elapsed, row.Used.Faults);
    }
    IOLog ("TOP %llu%%:%s\n", sum * 100 / elapsed, text);
    // 单位 MiB。压缩的内存写成“原来的大小/压缩后的大小”；空闲加文件缓存就是还能分给应用的
    auto  mib = [] (uint64_t count) { return static_cast<unsigned>(count * PAGE_SIZE >> 20); };
    IOLog ("MEMORY free %u, active %u, inactive %u, speculative %u, wired %u, files %u, compressed %llu/%llu, %d swap files\n", mib (vm_page_free_count),
           mib (vm_page_active_count), mib (vm_page_inactive_count), mib (vm_page_speculative_count), mib (vm_page_wire_count),
           mib (vm_page_pageable_external_count), c_segment_input_bytes >> 20, static_cast<uint64_t>(compressor_bytes_used) >> 20, vm_num_swap_files);
  }
}

extern "C" void gts7l_top_start (void)
{
  thread_t  thread;
  if (!PE_parse_boot_argn ("gts7l-top", &mTopSeconds, sizeof (mTopSeconds)) || (mTopSeconds == 0) || (mTopSeconds > 3600)) { return; }
  if (kernel_thread_start (ReportUsage, nullptr, &thread) == KERN_SUCCESS) { thread_deallocate (thread); }
}
