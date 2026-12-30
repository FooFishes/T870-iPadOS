// 让 Gts7lPen.cpp 在电脑上运行：它用到的内核函数、供电、I2C 总线和 HID 设备都由这里模仿。时间是模拟的，只在睡眠时往前走
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <functional>
#include <map>
#include <string>
#include <vector>

// ---- 模拟的世界 ----

struct Finished {};                              // 模拟的时间用完了
struct World {
  uint64_t now = 0, end = ~0ull;                 // 毫秒
  std::multimap<uint64_t, std::function<void()>> events;
  std::vector<std::string> log;
  std::map<uint64_t, uint32_t> registers;        // 按物理地址
  std::map<uint32_t, uint32_t> supply;           // 供电控制器里的值
  std::function<bool(uint8_t)> command;          // 发给芯片的一个字节，返回有没有应答
  std::function<bool(uint8_t *, unsigned)> read; // 从芯片读
  std::function<void(const uint8_t *, size_t)> report;
  bool supplyRefuses = false;                    // 供电控制器不确认写入
  bool publishRefuses;                              // HID 设备建不起来
  unsigned published;
  std::function<void()> supplied;                // 供电改变以后
  unsigned busStarts = 0;
  void at(uint64_t when, std::function<void()> what) { events.emplace(when, what); }
  void sleep(uint64_t length) {
    const uint64_t until = now + length;
    while (!events.empty() && events.begin()->first <= until) {
      auto what = events.begin()->second;
      now = std::max(now, events.begin()->first);
      events.erase(events.begin());
      what();
    }
    now = until;
    if (now >= end) throw Finished();
  }
  unsigned logged(const char *text) const { unsigned n = 0; for (const auto &line : log) n += line.find(text) != std::string::npos; return n; }
};
extern World world;

// ---- 内核 ----

typedef uint32_t IOOptionBits, thread_t;
typedef int wait_result_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
enum { KERN_SUCCESS = 0 };
constexpr uint64_t NSEC_PER_MSEC = 1000000;
template <class... A> void IOLog(const char *format, A... a) {
  char line[512];
  snprintf(line, sizeof line, format, a...);
  world.log.push_back(line);
  if (getenv("SHOW")) printf("%9.3f %s", world.now / 1e3, line);
}
template <class T> T max(T a, T b) { return a > b ? a : b; }
inline uint64_t mach_absolute_time() { return world.now * NSEC_PER_MSEC; }
inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
inline void IOSleep(unsigned ms) { world.sleep(ms); }
extern thread_continue_t started;                // 驱动启动的线程，由测试来运行
extern void *startedWith;
inline int kernel_thread_start(thread_continue_t body, void *parameter, thread_t *thread) { started = body; startedWith = parameter; *thread = 1; return KERN_SUCCESS; }
inline void thread_deallocate(thread_t) {}
inline bool PE_parse_boot_argn(const char *name, void *out, int) {
  if (strcmp(name, "gts7l-pen")) return false;
  *static_cast<uint32_t *>(out) = 4;
  return true;
}

struct OSObject { virtual ~OSObject() = default; };
struct OSArray : OSObject {
  static OSArray *withCapacity(unsigned) { return new OSArray; }
  void setObject(OSObject *) {}
  OSObject *getObject(unsigned) { return nullptr; }
  unsigned getCount() { return 0; }
};
struct OSNumber : OSObject { static OSNumber *withNumber(uint64_t, unsigned) { return new OSNumber; } };
struct OSDictionary : OSObject {
  static OSDictionary *withCapacity(unsigned) { return new OSDictionary; }
  void setObject(const char *, OSObject *) {}
};
struct IOService : OSObject {};
#define OSDynamicCast(type, object) dynamic_cast<type *>(object)
#define OSSafeReleaseNULL(p) do { delete (p); (p) = nullptr; } while (0)

// ---- 寄存器、供电、总线、HID ----

inline bool isThisChip() { return true; }
struct Registers {
  uint64_t base = 0;
  bool adopt(uint64_t address) { base = address; return true; }
  uint32_t read(unsigned offset) const { return world.registers[base + offset]; }
  void write(unsigned offset, uint32_t value) const { world.registers[base + offset] = value; }
  void release() { base = 0; }
};
inline uint64_t mapPhysical(uint64_t address, uint64_t, IOOptionBits) { return address; }

struct command_entry { uint32_t address; };
struct RpmhCommand { uint32_t address, value; };
struct Rpmh {
  bool start() { return true; }
  bool find(const char *name, command_entry *entry) { entry->address = strcmp(name, "ldoa13") ? 0x40500 : 0x40a00; return true; }
  bool read(uint32_t address, uint32_t *value) { *value = world.supply[address]; return true; }
  bool write(const RpmhCommand *list, unsigned count) {
    if (world.supplyRefuses) return false;
    for (unsigned i = 0; i < count; i++) world.supply[list[i].address] = list[i].value | 1u << 31;
    if (world.supplied) world.supplied();
    return true;
  }
};
struct I2cBus {
  struct Settings { uint64_t engine; unsigned a, b, c, pins[2]; int interrupt; unsigned group; };
  uint32_t lastError = 0;
  explicit I2cBus(const Settings &) {}
  bool start() { world.busStarts++; return true; }
  bool transfer(uint8_t, const uint8_t *out, unsigned length, uint8_t *, unsigned) { return length == 1 && world.command(*out); }
  bool receive(uint8_t, uint8_t *in, unsigned length) { return world.read(in, length); }
};
struct gts7l_hid_kind { const char *name; const uint8_t *descriptor; const size_t *descriptorSize; size_t reportSize; };
struct gts7l_event_hook { void (*mine)(IOService *, void *, IOOptionBits), (*original)(IOService *, void *, IOOptionBits); uintptr_t table[222]; };
inline IOService *gts7l_hid_publish(const gts7l_hid_kind *, OSDictionary *, gts7l_event_hook *) {
  static IOService device;
  if (world.publishRefuses) return nullptr;
  world.published++;
  return &device;
}
inline void gts7l_hid_send(IOService *, const uint8_t *report, size_t length) { world.report(report, length); }
