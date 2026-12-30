// 让 Microphone.cpp 在电脑上运行：它用到的内核函数、寄存器、SMMU 和通道，都由这里模仿。时间是模拟的，只在睡眠时往前走，
// 所以每次运行的结果都一样，也不用真的等。ADSP 由 adsp.c 扮演
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <functional>
#include <map>
#include <string>
#include <vector>

[[noreturn]] void failed(int line, const char *what);
#define CHECK(x) do { if (!(x)) failed(__LINE__, #x); } while (0)

// ---- 模拟的世界 ----

struct Finished {};                              // 模拟的时间用完了
struct World {
  uint64_t now = 0, end = ~0ull;                 // 微秒
  std::multimap<uint64_t, std::function<void()>> events;
  std::vector<std::string> log;
  std::map<uint64_t, uint32_t> registers;
  std::function<bool(const uint8_t *, uint32_t)> send;   // 发给 ADSP 的一条消息，返回有没有发出去
  uint8_t window[16384] = {};
  void at(uint64_t when, std::function<void()> what) { events.emplace(when, what); }
  // 走到下一件事，最远到 limit
  void step(uint64_t limit) {
    if (now >= end) throw Finished();
    if (limit > end) limit = end;
    if (events.empty() || events.begin()->first > limit) { now = limit; return; }
    auto what = events.begin()->second;
    if (events.begin()->first > now) now = events.begin()->first;
    events.erase(events.begin());
    what();
  }
  unsigned logged(const char *text) const { unsigned n = 0; for (const auto &line : log) n += line.find(text) != std::string::npos; return n; }
};
extern World world;

// ---- 内核 ----

#define PAGE_SIZE 16384
enum { THREAD_AWAKENED, THREAD_TIMED_OUT, THREAD_UNINT, KERN_SUCCESS = 0, kIODirectionInOut = 3, kIOMemoryPhysicallyContiguous = 0x10, kIOMapWriteCombineCache = 0x400,
       kIOMemoryMapperNone = 0x800 };
constexpr uint64_t kSecondScale = 1000000, kMillisecondScale = 1000;
typedef uint32_t IOOptionBits, thread_t;
typedef uint64_t IOByteCount;
typedef int wait_result_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
extern thread_continue_t started;                // 驱动启动的线程，由测试来运行
extern void *const kernel_task;

template <class... A> void IOLog(const char *format, A... a) {
  char line[512];
  snprintf(line, sizeof line, format, a...);
  world.log.push_back(line);
  if (getenv("SHOW")) printf("%9.3f %s", world.now / 1e6, line);
}
inline size_t min(size_t a, size_t b) { return a < b ? a : b; }
inline void clock_interval_to_deadline(uint32_t n, uint64_t scale, uint64_t *out) { *out = world.now + n * scale; }
inline void IOSleep(unsigned ms) { for (uint64_t until = world.now + ms * 1000; world.now < until;) world.step(until); }
inline void IODelay(unsigned us) { world.now += us; }

struct IOLock { bool held; const void *woken; };
inline IOLock *IOLockAlloc() { return new IOLock(); }
inline void IOLockLock(IOLock *l) { CHECK(!l->held); l->held = true; }         // 只有一个线程，再锁一次就是死锁
inline void IOLockUnlock(IOLock *l) { CHECK(l->held); l->held = false; }
inline void IOLockWakeup(IOLock *l, const void *event, bool) { CHECK(l->held); l->woken = event; }
inline int IOLockSleepDeadline(IOLock *l, const void *event, uint64_t deadline, int) {
  l->woken = nullptr;
  IOLockUnlock(l);
  while (l->woken != event && world.now < deadline) world.step(deadline);
  const bool woken = l->woken == event;
  IOLockLock(l);
  return woken ? THREAD_AWAKENED : THREAD_TIMED_OUT;
}
inline int IOLockSleep(IOLock *l, const void *event, int how) { return IOLockSleepDeadline(l, event, ~0ull, how); }
inline int kernel_thread_start(thread_continue_t body, void *, thread_t *thread) { started = body; *thread = 1; return KERN_SUCCESS; }
inline void thread_deallocate(thread_t) {}
inline bool PE_parse_boot_argn(const char *, void *, int) { return false; }

struct IOBufferMemoryDescriptor {
  uint8_t *data; IOByteCount length;
  static IOBufferMemoryDescriptor *inTaskWithOptions(void *, IOOptionBits, uint32_t bytes, uint64_t) {
    static uint8_t tables[0x8000];
    return new IOBufferMemoryDescriptor{bytes == sizeof world.window ? world.window : tables, bytes};
  }
  uint64_t getPhysicalSegment(IOByteCount, IOByteCount *size, IOOptionBits) { *size = length; return 0x90000000; }
  void *getBytesNoCopy() { return data; }
  IOByteCount getLength() { return length; }
};
#define OSSafeReleaseNULL(p) do { delete (p); (p) = nullptr; } while (0)

// ---- 寄存器和 SMMU ----

inline void barrier() {}
inline bool isThisChip() { return true; }
struct Registers {
  uint64_t base = 0;
  bool adopt(uint64_t address) { base = address; return true; }
  uint32_t read(unsigned offset) const { return world.registers[base + offset]; }
  void write(unsigned offset, uint32_t value) const { world.registers[base + offset] = value; }
};
inline uint64_t mapPhysical(uint64_t address, uint64_t, IOOptionBits) { return address; }

#define GPU_SMR_VALID (1u << 31)
inline uint32_t gpu_smr(uint16_t id, uint16_t mask) { return GPU_SMR_VALID | static_cast<uint32_t>(mask) << 16 | id; }
inline int gpu_smr_overlaps(uint32_t smr, uint16_t id, uint16_t) { return smr >> 31 && (smr & 0x7fff) == id; }
inline void gts7l_smmu_lock() {}
inline void gts7l_smmu_unlock() {}
enum { ArmSmmu4KRead = 1, ArmSmmu4KWrite = 2 };
enum ArmSmmu4KStatus { ArmSmmu4KSuccess };
struct ArmSmmu4KConfig { int input, output; uint64_t tables; int pages; };
struct ArmSmmu4KRange { uint64_t bus, physical; uint32_t bytes, access; int x, y; };
struct ArmSmmu4KResult {};
inline ArmSmmu4KStatus ArmSmmu4KBuild(const ArmSmmu4KConfig *, const ArmSmmu4KRange *, unsigned, uint64_t *, unsigned, ArmSmmu4KResult *) { return ArmSmmu4KSuccess; }
struct SmmuBank {
  static constexpr uint32_t faultBits = 0xc00001fe;
  uint32_t entries = 8, smr[128] = {}, s2cr[128] = {}, offset = 0;
  unsigned number = 0;
  ArmSmmu4KStatus status = ArmSmmu4KSuccess;
  struct { int phase; struct { uint32_t sctlr; } readback; uint32_t fault_status; } result = {};
  bool readTable() { return true; }
  bool program(const ArmSmmu4KConfig *, const ArmSmmu4KResult *, unsigned first, unsigned) { number = first; offset = 0x1000; return true; }
  bool attach(unsigned entry, uint32_t match) { smr[entry] = match; return true; }
  uint32_t fault() const { return 0; }
  uint64_t faultAddress() const { return 0; }
  uint32_t faultReason() const { return 0; }
};

// ---- 供电和通道 ----

struct command_entry { uint32_t address; };
struct RpmhCommand { uint32_t address, value; };
struct Rpmh {
  bool start() { return true; }
  bool find(const char *, command_entry *entry) { entry->address = 0x40000; return true; }
  bool read(uint32_t, uint32_t *value) { *value = 1; return true; }
  bool write(const RpmhCommand *, unsigned) { return true; }
};
struct glink_channel { uint32_t sent, received, theirsCount, oursCount; };
struct glink { glink_channel channels[1]; uint32_t broken; };
namespace dsp { struct Link { IOLock *lock; struct glink *glink; }; }
typedef void (*DspReceive)(void *, const void *, size_t);
struct DspChannel { dsp::Link *link; int number; DspReceive receive; };
enum class Processor { sensors, audio };
extern DspChannel theChannel;
inline bool dsp_start(Processor) { return true; }
inline DspChannel *dsp_open(Processor, const char *, DspReceive receive, void *) { theChannel.receive = receive; return &theChannel; }
inline bool dsp_send(DspChannel *, const void *data, size_t size) { return size && world.send(static_cast<const uint8_t *>(data), static_cast<uint32_t>(size)); }
