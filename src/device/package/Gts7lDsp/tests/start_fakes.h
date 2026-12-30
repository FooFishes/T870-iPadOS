// dsp_start_test.cpp 和 dsp_sensors_test.cpp 用的内核函数
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <condition_variable>
#include <mutex>

typedef int wait_result_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
enum { THREAD_UNINT };
struct IOLock { std::mutex mutex; std::condition_variable_any changed; };
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockLock(IOLock *l) { l->mutex.lock(); }
inline void IOLockUnlock(IOLock *l) { l->mutex.unlock(); }
inline int IOLockSleep(IOLock *l, const void *, int) { l->changed.wait(l->mutex); return 0; }     // 可能多醒几次，驱动都会重新检查
inline void IOLockWakeup(IOLock *l, const void *, bool) { l->changed.notify_all(); }
inline void IOLog(const char *format, ...) {                // 设了 DSP_LOG 时写出来
  static const bool wanted = getenv("DSP_LOG");
  if (!wanted) return;
  va_list list;
  va_start(list, format);
  vprintf(format, list);
  va_end(list);
}
inline bool isThisChip() { return true; }
inline bool PE_parse_boot_argn(const char *name, void *out, int) {
  *static_cast<uint32_t *>(out) = strcmp(name, "gts7l-dsp") ? 3 : 8;       // 两颗都启动，走到第 8 级
  return true;
}
