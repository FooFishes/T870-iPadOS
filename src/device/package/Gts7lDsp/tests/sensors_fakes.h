// dsp_sensors_test.cpp 用的内核函数和 SMMU。时间比真的快 speed 倍
#pragma once
#include <atomic>
#include <chrono>
#include <thread>
#include "start_fakes.h"

#ifndef SPEED
#define SPEED 50
#endif
constexpr unsigned speed = SPEED;
typedef uint64_t AbsoluteTime, IOByteCount;
typedef uint32_t IOOptionBits;
enum { THREAD_TIMED_OUT = 1, kMillisecondScale = 1000000, kIODirectionInOut = 3, kIOMapWriteCombineCache = 0, kIOMemoryPhysicallyContiguous = 0, kIOMemoryMapperNone = 0 };
constexpr size_t PAGE_SIZE = 0x4000;
static void *const kernel_task = nullptr;
template <class T> T min(T a, T b) { return a < b ? a : b; }
inline uint64_t mach_absolute_time() { return static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) * speed; }
inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) { *t = ns; }
inline void clock_interval_to_deadline(uint32_t count, uint32_t scale, AbsoluteTime *out) { *out = mach_absolute_time() + static_cast<uint64_t>(count) * scale; }
inline void IOSleep(unsigned milliseconds) { std::this_thread::sleep_for(std::chrono::microseconds(milliseconds * 1000ull / speed)); }
inline int IOLockSleepDeadline(IOLock *l, const void *, AbsoluteTime until, int) {
  const uint64_t now = mach_absolute_time();
  if (until <= now) return THREAD_TIMED_OUT;
  l->changed.wait_for(l->mutex, std::chrono::nanoseconds((until - now) / speed));
  return mach_absolute_time() >= until ? THREAD_TIMED_OUT : 0;
}
inline std::atomic<size_t> allocated;                       // 还没有释放的字节数
inline void *IOMallocData(size_t bytes) { allocated += bytes; return malloc(bytes); }
inline void *IOMallocZeroData(size_t bytes) { allocated += bytes; return calloc(1, bytes); }
inline void IOFreeData(void *data, size_t bytes) { allocated -= bytes; free(data); }
inline void barrier() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

struct IOBufferMemoryDescriptor {
  uint8_t *data; size_t bytes;
  static inline IOBufferMemoryDescriptor *first;
  static IOBufferMemoryDescriptor *inTaskWithOptions(void *, IOOptionBits, size_t bytes, size_t) {
    auto *m = new IOBufferMemoryDescriptor{static_cast<uint8_t *>(calloc(1, bytes)), bytes};
    if (!first) first = m;
    return m;
  }
  uint64_t getPhysicalSegment(IOByteCount at, IOByteCount *length, IOOptionBits) { *length = bytes - at; return 0x100000 + at; }
  void *getBytesNoCopy() { return data; }
};

enum ArmSmmu4KStatus { ArmSmmu4KSuccess };
enum { ArmSmmu4KRead = 1, ArmSmmu4KWrite = 2 };
struct ArmSmmu4KConfig { unsigned in, out; uint64_t tables; size_t pages; };
struct ArmSmmu4KResult { unsigned phase; };
struct ArmSmmu4KRange { uint64_t from, to, bytes; int access, a, b; };
inline ArmSmmu4KStatus ArmSmmu4KBuild(const ArmSmmu4KConfig *, const ArmSmmu4KRange *, size_t, uint64_t *, size_t, ArmSmmu4KResult *) { return ArmSmmu4KSuccess; }
constexpr uint32_t GPU_SMR_VALID = 1u << 31;
inline uint32_t gpu_smr(uint32_t stream, uint32_t) { return GPU_SMR_VALID | stream; }
inline bool gpu_smr_overlaps(uint32_t, uint32_t, uint32_t) { return false; }
inline void gts7l_smmu_lock() {}
inline void gts7l_smmu_unlock() {}
struct SmmuBank {
  struct { uint32_t read(uint32_t) const { return 0; } } smmu;
  uint32_t entries = 8, smr[128] = {}, s2cr[128] = {}, offset = 0;
  unsigned number = 0, status = 0;
  ArmSmmu4KResult result = {};
  bool readTable() { return true; }
  bool program(const ArmSmmu4KConfig *, const ArmSmmu4KResult *, unsigned first, unsigned) { number = first; return true; }
  bool attach(unsigned, uint32_t) { return true; }
  uint32_t fault() const { return 0; }
  uint64_t faultAddress() const { return 0; }
  uint32_t faultReason() const { return 0; }
};
