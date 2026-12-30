// 让整个蓝牙驱动在电脑上运行：内核函数、串口引擎和芯片都由这里模仿。
// 时间是模拟的，只在睡眠和等待时往前走；几个线程轮流运行，同一时刻只有一个，所以每次的结果都一样，也不用真的等。
// 驱动卡在循环里也是一种失败：下面的操作都有次数上限（limit），到了就结束，不会一直占用内存
#pragma once
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <list>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

[[noreturn]] void failed(int line, const std::string &what);
#define CHECK(x) do { if (!(x)) failed(__LINE__, #x); } while (0)
inline void limit(uint64_t &count, uint64_t most, const char *what) { if (++count > most) failed(__LINE__, std::string("too many times: ") + what); }

// ---- 时间和线程 ----

struct Task { uint64_t wake = 0; const void *event = nullptr; bool woken = false; };
struct Scheduler {
  uint64_t now = 0;                                                // 微秒
  std::list<Task> tasks{1};
  Task *current = &tasks.front();
  std::mutex mutex;
  std::condition_variable changed;
  unsigned locks = 0;                                              // 拿着锁的时候不应该睡眠
  uint64_t blocks = 0;
  void start(void (*body)(void *, int)) {
    std::unique_lock guard(mutex);
    Task *task = &tasks.emplace_back();
    task->wake = now;
    std::thread([=, this] { { std::unique_lock own(mutex); changed.wait(own, [&] { return current == task; }); } body(nullptr, 0); block(~0ull); }).detach();
  }
  // 睡到 until，或者被叫醒
  void block(uint64_t until) {
    CHECK(!locks);
    limit(blocks, 2000000, "sleep");
    std::unique_lock guard(mutex);
    Task *self = current;
    self->wake = self->woken ? now : until;
    current = &*std::min_element(tasks.begin(), tasks.end(), [](const Task &a, const Task &b) { return a.wake < b.wake; });
    if (current->wake == ~0ull) failed(__LINE__, "every thread sleeps forever");
    now = std::max(now, current->wake);
    changed.notify_all();
    changed.wait(guard, [&] { return current == self; });
    self->event = nullptr; self->woken = false;
  }
};
extern Scheduler scheduler;
extern std::vector<std::string> lines;                             // 日志

enum { THREAD_UNINT, THREAD_AWAKENED, THREAD_CONTINUE_NULL, KERN_SUCCESS = 0 };
constexpr uint64_t kMillisecondScale = 1000;
typedef int wait_result_t, errno_t;
typedef Task *thread_t;
inline void IOSleep(unsigned ms) { scheduler.block(scheduler.now + ms * 1000); }
inline void IODelay(unsigned us) { scheduler.now += us; }
inline uint64_t mach_absolute_time() { return scheduler.now; }
inline void absolutetime_to_nanoseconds(uint64_t time, uint64_t *out) { *out = time * 1000; }
inline void clock_interval_to_deadline(uint32_t n, uint64_t scale, uint64_t *out) { *out = scheduler.now + n * scale; }
inline thread_t current_thread() { return scheduler.current; }
inline void assert_wait_deadline(const void *event, int, uint64_t until) { scheduler.current->event = event; scheduler.current->woken = false; scheduler.current->wake = until; }
inline void clear_wait(thread_t thread, int) { thread->woken = true; }
inline void thread_block(int) { scheduler.block(scheduler.current->wake); }
inline void thread_wakeup(const void *event) { for (Task &task : scheduler.tasks) if (task.event == event) { task.woken = true; task.wake = scheduler.now; } }
inline int kernel_thread_start(void (*body)(void *, wait_result_t), void *, thread_t *) { scheduler.start(body); return KERN_SUCCESS; }
inline void thread_deallocate(thread_t) {}

template <class... A> void IOLog(const char *format, A... a) {
  static uint64_t count;
  limit(count, 20000, "log");
  char line[512];
  snprintf(line, sizeof line, format, a...);
  lines.push_back(line);
  if (getenv("SHOW")) printf("%10.3f %s", static_cast<double>(scheduler.now) / 1e6, line);
}
inline size_t min(size_t a, size_t b) { return a < b ? a : b; }

struct IOLock { bool held; };
extern bool noMemory;
inline IOLock *IOLockAlloc() { return noMemory ? nullptr : new IOLock(); }
inline void IOLockLock(IOLock *l) { CHECK(!l->held); l->held = true; scheduler.locks++; }
inline void IOLockUnlock(IOLock *l) { CHECK(l->held); l->held = false; scheduler.locks--; }

bool PE_parse_boot_argn(const char *name, void *value, int size);
extern int gIODTPlane;
struct IORegistryEntry {
  static IORegistryEntry *fromPath(const char *, int) { static IORegistryEntry node; return &node; }
  void setProperty(const char *, void *, unsigned) {}
  void release() {}
};

// ---- 寄存器和 DMA ----

typedef uint32_t IOOptionBits;
typedef uint64_t IOByteCount;
struct IOMemoryMap;
enum { kIODirectionInOut = 3, kIOMemoryPhysicallyContiguous = 0x10, kIOMapWriteCombineCache = 0x400 };
extern void *const kernel_task;
uint32_t readRegister(uint64_t address);
void writeRegister(uint64_t address, uint32_t value);
struct Registers {
  uint64_t base = 0;
  bool adopt(uint64_t address) { base = address; return true; }
  uint32_t read(unsigned offset) const { return readRegister(base + offset); }
  void write(unsigned offset, uint32_t value) const { writeRegister(base + offset, value); }
  void release() {}
};
inline uint64_t mapPhysical(uint64_t address, uint64_t, IOOptionBits = 0) { return address; }
inline void barrier() {}
extern uint8_t shared[8192];                                       // 串口驱动的缓冲区
struct IOBufferMemoryDescriptor {
  static IOBufferMemoryDescriptor *inTaskWithOptions(void *, IOOptionBits, uint32_t bytes, uint64_t) { CHECK(bytes == sizeof shared); static IOBufferMemoryDescriptor one; return &one; }
  uint64_t getPhysicalSegment(IOByteCount, IOByteCount *size) { *size = sizeof shared; return 0x90000000; }
  void *getBytesNoCopy() { return shared; }
};

// ---- 内核控制接口 ----

typedef struct kern_ctl *kern_ctl_ref;
struct sockaddr_ctl { uint32_t sc_unit; };
typedef struct mbuf { std::vector<uint8_t> bytes; } *mbuf_t;
inline mbuf_t mbuf_next(mbuf_t) { return nullptr; }
inline size_t mbuf_len(mbuf_t m) { return m->bytes.size(); }
inline void mbuf_copydata(mbuf_t m, size_t at, size_t length, void *out) { CHECK(at + length <= m->bytes.size()); memcpy(out, m->bytes.data() + at, length); }
inline void mbuf_freem(mbuf_t m) { delete m; }
struct kern_ctl_reg {
  char ctl_name[96]; uint32_t ctl_flags, ctl_sendsize, ctl_recvsize;
  errno_t (*ctl_connect)(kern_ctl_ref, sockaddr_ctl *, void **);
  errno_t (*ctl_disconnect)(kern_ctl_ref, uint32_t, void *);
  errno_t (*ctl_send)(kern_ctl_ref, uint32_t, void *, mbuf_t, int);
  errno_t (*ctl_getopt)(kern_ctl_ref, uint32_t, void *, int, void *, size_t *);
  errno_t (*ctl_setopt)(kern_ctl_ref, uint32_t, void *, int, void *, size_t);
};
enum { CTL_FLAG_REG_SOCK_STREAM = 4 };
constexpr unsigned long TIOCGETA = 0x40487413, TIOCSETA = 0x80487414;
errno_t ctl_register(kern_ctl_reg *registration, kern_ctl_ref *control);
errno_t ctl_enqueuedata(kern_ctl_ref, uint32_t unit, void *data, size_t length, uint32_t flags);
inline int current_proc() { return 0; }
inline const char *proc_best_name(int) { return "test"; }
