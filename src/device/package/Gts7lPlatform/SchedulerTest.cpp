// SPDX-License-Identifier: MIT
// 大小核调度的测试，启动参数 gts7l-sched-test=N，由 Performance.cpp 用两种设置交替运行。
// 启动时大核总是忙的，看不出“小核忙、大核闲”时会怎样，所以自己制造这种负载：
// 八个线程不停计算 3 秒，统计它们在两种核心上完成的量；同时一个界面优先级的线程每 8 毫秒醒一次，量它被耽误多久。
#include <IOKit/IOLib.h>
extern "C" {
#include <kern/clock.h>
#include <kern/thread.h>
int cpu_number(void);
kern_return_t kernel_thread_start_priority(thread_continue_t function, void *parameter, integer_t priority, thread_t *thread);   // osfmk/kern/thread.h
}

namespace {
constexpr unsigned workers = 8;
constexpr int uiPriority = 47, blockLoops = 20000;   // 优先级的数值见 osfmk/kern/sched.h
struct alignas(128) Worker { uint64_t small, big; };
Worker work[workers];
uint64_t delayed, longest, wakes;
bool stop;
int running;

void finish() {
  __atomic_sub_fetch(&running, 1, __ATOMIC_RELEASE);
  thread_terminate(current_thread());
}

void compute(void *parameter, wait_result_t) {
  Worker &mine = *static_cast<Worker *>(parameter);
  while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
    uint64_t loops = blockLoops;
    __asm__ volatile("1: subs %0, %0, #1\n b.ne 1b\n" : "+r"(loops) : : "cc");
    (cpu_number() < 4 ? mine.small : mine.big)++;
  }
  finish();
}

void wakeUp(void *, wait_result_t) {
  uint64_t interval;
  clock_interval_to_absolutetime_interval(8, kMillisecondScale, &interval);
  while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
    const uint64_t due = mach_absolute_time() + interval;
    clock_delay_until(due);
    const uint64_t late = mach_absolute_time() - due;
    delayed += late;
    longest = max(longest, late);
    wakes++;
  }
  finish();
}

void run(const char *setting, const char *kind, int priority) {
  memset(work, 0, sizeof(work));
  delayed = longest = wakes = 0;
  __atomic_store_n(&stop, false, __ATOMIC_RELEASE);
  auto begin = [](thread_continue_t function, void *parameter, int level) {
    thread_t thread;
    __atomic_add_fetch(&running, 1, __ATOMIC_RELAXED);
    if (kernel_thread_start_priority(function, parameter, level, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else __atomic_sub_fetch(&running, 1, __ATOMIC_RELAXED);
  };
  begin(wakeUp, nullptr, uiPriority);
  for (Worker &worker : work) begin(compute, &worker, priority);
  IOSleep(3000);
  __atomic_store_n(&stop, true, __ATOMIC_RELEASE);
  for (int i = 0; i < 100 && __atomic_load_n(&running, __ATOMIC_ACQUIRE); i++) IOSleep(100);
  uint64_t small = 0, big = 0, least = UINT64_MAX, most = 0, average = 0, worst = 0;
  for (const Worker &worker : work) {
    small += worker.small;
    big += worker.big;
    least = min(least, worker.small + worker.big);
    most = max(most, worker.small + worker.big);
  }
  absolutetime_to_nanoseconds(wakes ? delayed / wakes : 0, &average);
  absolutetime_to_nanoseconds(longest, &worst);
  IOLog("SCHEDULER %s, 8 %s threads: %llu blocks on small, %llu on big cores, each thread %llu to %llu; a UI thread woke %llu times, late by %llu/%llu us (average/longest)\n", setting, kind,
        small, big, least, most, wakes, average / 1000, worst / 1000);
}
}  // namespace

void schedulerTest(const char *setting) {
  run(setting, "background", 4);
  run(setting, "default", 31);
}
