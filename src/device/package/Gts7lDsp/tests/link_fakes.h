// dsp_link_test.cpp 用的内核函数：睡眠、叫醒和线程
#pragma once
#define SPEED 10
#include <thread>
#include "sensors_fakes.h"

typedef int thread_t;
typedef const void *event_t;
enum { THREAD_NULL = 0, THREAD_AWAKENED = 0, KERN_SUCCESS = 0 };
constexpr uint64_t NSEC_PER_MSEC = 1000000, kSecondScale = 1000000000;
#define THREAD_CONTINUE_NULL nullptr
template <class T> T max(T a, T b) { return a > b ? a : b; }
inline void IOLockFree(IOLock *l) { delete l; }

struct Sleeper { event_t event = nullptr; bool woken = false; uint64_t until = 0; Sleeper *next = nullptr; };
inline std::mutex sleepLock;
inline std::condition_variable sleepCame;
inline Sleeper *sleepers;
inline thread_local Sleeper me;
inline void assert_wait_timeout(event_t event, int, unsigned milliseconds, uint64_t scale) {
  std::lock_guard<std::mutex> hold(sleepLock);
  me = {event, false, mach_absolute_time() + milliseconds * scale, sleepers};
  sleepers = &me;
}
inline thread_t current_thread() { return 1; }
inline void clear_wait(thread_t, int) { std::lock_guard<std::mutex> hold(sleepLock); me.woken = true; }
inline void thread_wakeup(event_t event) {
  std::lock_guard<std::mutex> hold(sleepLock);
  for (Sleeper *s = sleepers; s; s = s->next) if (s->event == event) s->woken = true;
  sleepCame.notify_all();
}
inline void thread_block(void *) {
  std::unique_lock<std::mutex> hold(sleepLock);
  const uint64_t now = mach_absolute_time();
  if (now < me.until) sleepCame.wait_for(hold, std::chrono::nanoseconds((me.until - now) / speed), [] { return me.woken; });
  Sleeper **at = &sleepers;
  while (*at != &me) at = &(*at)->next;
  *at = me.next;
}
inline int kernel_thread_start(thread_continue_t body, void *context, thread_t *) { std::thread([=] { body(context, 0); }).detach(); return KERN_SUCCESS; }
inline void thread_deallocate(thread_t) {}
