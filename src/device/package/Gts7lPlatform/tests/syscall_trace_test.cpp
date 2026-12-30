// 停住的线程的记录（SyscallTrace.cpp），在电脑上用假的内核接口编译运行，由 run.sh 启动。
// 线程编号、进程和时间都由这里决定，报告线程是真的线程，每次 IOSleep 时停下，等这里放它走一遍。
#include <pthread.h>
#include <semaphore.h>
#include <stdlib.h>
#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include "kernel.h"

extern "C" {
void gts7l_stuck_start (void);
void gts7l_stuck_enter (int code, const uint64_t *arguments, const uint64_t *caller);
void gts7l_stuck_exit (void);
extern unsigned int  gts7l_tracing;
unsigned int  vm_page_free_count, vm_page_active_count, vm_page_inactive_count, vm_page_wire_count, vm_page_speculative_count, vm_page_pageable_external_count;
int           vm_num_swap_files;
int64_t       compressor_bytes_used;
uint64_t      c_segment_input_bytes;
}

static int  checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf ("失败 %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)

struct lock { pthread_mutex_t Mutex; };
static thread_local uint64_t  self;               // 正在扮演的线程，进程号是 1000 起、每个进程 1000 个线程
static thread_local int       held;
static const char             *stuckArgument;     // 启动参数 gts7l-stuck
static std::atomic<uint64_t>  now, tick;          // 每次读时间前进 tick
static std::atomic<int>       references;
static std::mutex             guard;
static std::set<uint64_t>     alive;
static std::vector<std::string>  lines;
static sem_t                  go, done;
static int                    allocations;

static int pidOf (uint64_t thread) { return (int)(1000 + thread / 1000); }

void IOLog (const char *format, ...)
{
  char     text[1024];
  va_list  list;
  va_start (list, format);
  vsnprintf (text, sizeof (text), format, list);
  va_end (list);
  CHECK (held == 0);
  std::lock_guard<std::mutex>  hold (guard);
  lines.push_back (text);
}
void IOSleep (unsigned) { sem_post (&done); sem_wait (&go); }
void *IOMallocZero (size_t size) { allocations++; return calloc (1, size); }
IOSimpleLock *IOSimpleLockAlloc (void) { auto *l = new lock; pthread_mutex_init (&l->Mutex, nullptr); return l; }
void IOSimpleLockLock (IOSimpleLock *lock) { pthread_mutex_lock (&lock->Mutex); held++; }
void IOSimpleLockUnlock (IOSimpleLock *lock) { held--; pthread_mutex_unlock (&lock->Mutex); }
int kernel_thread_start (void (*entry) (void *, wait_result_t), void *context, thread_t *thread)
{
  struct Start { void (*Entry) (void *, wait_result_t); void *Context; };
  pthread_t  started;
  references++;
  *thread = reinterpret_cast<thread_t> (1);
  return pthread_create (&started, nullptr, [] (void *at) -> void * { auto s = *static_cast<Start *> (at); s.Entry (s.Context, 0); return nullptr; },
                         new Start {entry, context});
}
extern "C" {
void     thread_deallocate (thread_t) { references--; }
thread_t current_thread (void) { return reinterpret_cast<thread_t> (self); }
uint64_t thread_tid (thread_t thread) { return reinterpret_cast<uint64_t> (thread); }
uint64_t mach_absolute_time (void) { return now += tick; }
void     absolutetime_to_nanoseconds (uint64_t time, uint64_t *nanoseconds) { *nanoseconds = time * NSEC_PER_SEC; }
proc_t   proc_find (int pid)
{
  std::lock_guard<std::mutex>  hold (guard);
  auto  first = alive.lower_bound ((uint64_t)(pid - 1000) * 1000);
  if ((first == alive.end ()) || (pidOf (*first) != pid)) { return nullptr; }
  references++;
  return reinterpret_cast<proc_t> ((uintptr_t)pid);
}
int      proc_rele (proc_t) { references--; return 0; }
task_t   proc_task (proc_t p) { return reinterpret_cast<task_t> (p); }
thread_t task_findtid (task_t task, uint64_t tid)
{
  std::lock_guard<std::mutex>  hold (guard);
  if ((alive.count (tid) == 0) || (pidOf (tid) != (int)(uintptr_t)task)) { return nullptr; }
  references++;
  return reinterpret_cast<thread_t> (tid);
}
int      proc_selfpid (void) { return pidOf (self); }
void     proc_selfname (char *name, int size) { snprintf (name, size, "%s", self % 1000 == 999 ? "other" : "watched"); }
void     proc_name (int, char *name, int) { *name = 0; }
void     fill_taskprocinfo (task_t, struct proc_taskinfo *) {}
int      kernel_sysctlbyname (const char *, void *, size_t *, void *, size_t) { return 0; }
uint64_t vm_swap_get_used_space (void) { return 0; }
int      copyin (uint64_t from, void *to, size_t size) { CHECK (held == 0); if (from < 0x1000) { return EFAULT; } memcpy (to, (void *)from, size); return 0; }
int      copyinstr (uint64_t, void *, size_t, size_t *) { return EFAULT; }
int      PE_parse_boot_argn (const char *name, void *value, int size)
{
  if ((strcmp (name, "gts7l-stuck") != 0) || (stuckArgument == nullptr)) { return 0; }
  snprintf (static_cast<char *> (value), size, "%s", stuckArgument);
  return 1;
}
int      scnprintf (char *text, size_t size, const char *format, ...)
{
  va_list  list;
  va_start (list, format);
  const int  n = vsnprintf (text, size, format, list);
  va_end (list);
  return size == 0 ? 0 : n < (int)size ? n : (int)size - 1;
}
char     *strnstr (const char *, const char *, size_t) { return nullptr; }
}

static void born (uint64_t thread) { std::lock_guard<std::mutex> hold (guard); alive.insert (thread); }
static void killed (uint64_t thread) { std::lock_guard<std::mutex> hold (guard); alive.erase (thread); }
static void enter (uint64_t thread, int code, uint64_t value = 7)
{
  const uint64_t  arguments[4] = {value, value, value, value}, caller[3] = {value, value, 0};
  self = thread;
  gts7l_stuck_enter (code, arguments, caller);
}
static void leave (uint64_t thread) { self = thread; gts7l_stuck_exit (); }
static void ends (uint64_t thread) { enter (thread, 361); killed (thread); }

// 让报告线程看一遍，返回这一遍写的日志
static std::vector<std::string> pass (void)
{
  { std::lock_guard<std::mutex> hold (guard); lines.clear (); }
  sem_post (&go);
  sem_wait (&done);
  std::lock_guard<std::mutex>  hold (guard);
  return lines;
}
static int count (const std::vector<std::string> &log, const char *text)
{
  int  n = 0;
  for (auto &line : log) { n += line.find (text) != std::string::npos; }
  return n;
}
static bool reports (uint64_t thread)
{
  char  text[64];
  snprintf (text, sizeof (text), "STUCK watched[%d:%llx] 4(", pidOf (thread), (unsigned long long)thread);
  enter (thread, 4);
  now += 15;
  const bool  found = count (pass (), text) == 1;
  leave (thread);
  return found;
}

int main (void)
{
  sem_init (&go, 0, 0);
  sem_init (&done, 0, 0);
  // 平时没有启动参数：不分配内存，也不打开入口处的开关
  gts7l_stuck_start ();
  enter (1, 4);
  leave (1);
  CHECK ((gts7l_tracing == 0) && (allocations == 0));

  stuckArgument = "one/watched";
  gts7l_stuck_start ();
  CHECK (gts7l_tracing == 1);
  sem_wait (&done);
  lines.clear ();

  // 1,024 个线程依次进来又退出，之后的线程仍有位置
  for (uint64_t thread = 1; thread <= 1024; thread++) {
    if (thread % 1000 == 999) { continue; }
    born (thread);
    enter (thread, 4);
    leave (thread);
    ends (thread);
  }
  born (2000);
  CHECK (reports (2000));
  CHECK (count (pass (), "table full") == 0);

  // 被结束的线程不会经过 361，由报告线程清理。同一个进程里还有活着的，也有整个进程都不在的
  for (uint64_t thread = 3000; thread < 3900; thread++) { born (thread); enter (thread, 4); killed (thread); if (thread % 300 == 299) { pass (); } }
  CHECK (reports (2000));
  for (uint64_t thread = 2001; thread < 2500; thread++) { born (thread); enter (thread, 4); leave (thread); }
  for (uint64_t thread = 2001; thread < 2500; thread++) { killed (thread); }
  pass ();
  for (uint64_t thread = 5000; thread < 5500; thread++) { born (thread); enter (thread, 4); leave (thread); }
  CHECK (reports (5499));
  CHECK (count (pass (), "table full") == 0);

  // 同时活着的太多：没有位置的调用要计数，数量不变时不重复报告；有了位置就恢复
  for (uint64_t thread = 5500; thread < 5600; thread++) { born (thread); enter (thread, 4); leave (thread); }
  auto  log = pass ();
  CHECK (count (log, "STUCK table full: 89 calls not recorded") == 1);     // 500 + 100 + 线程 2000，共 601 个
  CHECK (count (pass (), "table full") == 0);
  for (uint64_t thread = 5000; thread < 5600; thread++) { ends (thread); }
  CHECK (reports (2000));

  // 同一处停住满 10、30、90 秒各报告一次；满 30 秒时列出这个进程的线程，不列已经退出的和别的进程的
  for (uint64_t thread = 6000; thread < 6004; thread++) { born (thread); enter (thread, 301, thread); }
  leave (6001);
  ends (6002);
  born (6999);
  enter (6999, 301);       // 没有要求记录这个程序
  int  stuck = 0, inside = 0, outside = 0;
  for (int second = 0; second < 100; second += 5) {
    now += 5;
    log = pass ();
    stuck += count (log, "STUCK watched[1006:1770]");
    inside += count (log, "THREAD in watched[1006:");
    outside += count (log, "THREAD out watched[1006:");
    CHECK (count (log, "other") == 0 && count (log, "[1006:1772]") == 0 && count (log, "THREAD") == count (log, "watched[1006:") - count (log, "STUCK watched[1006:"));
  }
  CHECK ((stuck == 3) && (inside == 2) && (outside == 1));
  for (uint64_t thread : {6000, 6001, 6003}) { ends (thread); }

  // 报告的每一条都是完整的：线程不停地换调用时，参数和调用栈都属于同一次。时间走得很快，每次都够 10 秒
  tick = 20;
  std::atomic<bool>  stop (false);
  std::vector<pthread_t>  writers (3);
  static std::atomic<uint64_t>  next (7001);
  static std::atomic<bool>  *finish;
  finish = &stop;
  for (auto &w : writers) {
    pthread_create (&w, nullptr, [] (void *) -> void * {
      const uint64_t  thread = next++;
      born (thread);
      for (uint64_t value = 1; !*finish; value++) { enter (thread, 4, value * 0x1001); }
      ends (thread);
      return nullptr;
    }, nullptr);
  }
  int  whole = 0, torn = 0;
  for (int i = 0; i < 4000; i++) {
    for (auto &line : pass ()) {
      unsigned long long  a[4], f[2];
      if (sscanf (line.c_str (), "STUCK watched[1007:%*x] 4(%llx, %llx, %llx, %llx) %*us: %llx %llx", &a[0], &a[1], &a[2], &a[3], &f[0], &f[1]) != 6) { continue; }
      const bool  same = (a[0] == a[1]) && (a[1] == a[2]) && (a[2] == a[3]) && (a[3] == f[0]) && (f[0] == f[1]);
      (same ? whole : torn)++;
    }
  }
  stop = true;
  for (auto &w : writers) { pthread_join (w, nullptr); }
  CHECK ((whole > 100) && (torn == 0));
  CHECK (references == 0);     // 每次找到的进程和线程都放掉了
  printf ("syscall_trace：%d 项检查，%d 项失败（完整 %d，不完整 %d）\n", checks, failures, whole, torn);
  return failures != 0;
}
