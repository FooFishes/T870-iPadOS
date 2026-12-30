// SPDX-License-Identifier: MIT
// SM-T870 的方向、运动和光线数据，交给 iPadOS。
//
// 向系统发布几个事件服务（IOHIDEventService 的子类），CoreMotion 按用法找到它们：
//   0x20/0x8A   设备方向，屏幕旋转用它。苹果的设备由协处理器判断方向，这里在内核里由加速度算出（MotionEvent.c）
//   0xFF00/3    加速度计      0xFF00/9    陀螺仪      0xFF00/0xA  磁力计      0xFF00/4    光线，自动亮度用它
// CoreMotion 还想用 AppleSPULib 插件设置协处理器，找不到时只记一条日志，不影响方向。
//
// 启动参数
//   gts7l-motion=1          发布服务，数据来自传感器驱动（MotionSample.h）。没有数据时，同时按两个音量键转 90 度
//   gts7l-motion=2          不需要传感器：模拟一台慢慢转动的平板，每个方向的光线也不同
//   gts7l-motion-period=N   模拟时每 N 秒转 90 度，默认 20，0 表示只用音量键
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <pexpert/pexpert.h>
#include "MotionEvent.h"
#include "OriginalEventService.h"

#define LOG(format, ...) IOLog("Gts7lMotion: " format "\n", ##__VA_ARGS__)

// IOHIDEvent::withBytes，由构建脚本绑定
extern "C" OSObject *gts7l_event_with_bytes(const void *bytes, IOByteCount size);

class Gts7lMotionService : public IOHIDEventService {
  OSDeclareDefaultStructors(Gts7lMotionService)
public:
  struct Kind { const char *name; uint16_t page, usage; uint32_t interval; };   // interval 的单位是微秒
  static Gts7lMotionService *publish(IOService *provider, const Kind &kind);
  IOReturn setSystemProperties(OSDictionary *properties) override;
  uint32_t wanted() const { return __atomic_load_n(&interval, __ATOMIC_RELAXED); }
  uint64_t since() const { return __atomic_load_n(&started, __ATOMIC_RELAXED); }
  void send(const uint8_t *bytes, size_t size);
  OSString *getProduct() override { return product; }
  OSArray *getDeviceUsagePairs() override { return usages; }
  UInt32 getReportInterval() override { return kind->interval; }
  void free() override { OSSafeReleaseNULL(product); OSSafeReleaseNULL(usages); IOHIDEventService::free(); }
private:
  const Kind *kind;
  OSString *product;
  OSArray *usages;
  uint64_t sent;       // 只在工作循环里改
  uint32_t interval;   // 系统要求的间隔，微秒
  uint64_t started;    // 间隔从 0 变成别的值的时间
};
OSDefineMetaClassAndStructors(Gts7lMotionService, IOHIDEventService)

Gts7lMotionService *Gts7lMotionService::publish(IOService *provider, const Kind &kind) {
  auto *service = OSTypeAlloc(Gts7lMotionService);
  if (!service || !service->init()) { OSSafeReleaseNULL(service); return nullptr; }
  service->kind = &kind;
  service->product = OSString::withCString(kind.name);
  OSNumber *page = OSNumber::withNumber(kind.page, 32), *usage = OSNumber::withNumber(kind.usage, 32);
  OSDictionary *pair = OSDictionary::withCapacity(2);
  if (page && usage && pair) {
    pair->setObject("DeviceUsagePage", page);
    pair->setObject("DeviceUsage", usage);
    const OSObject *const list[] = {pair};
    service->usages = OSArray::withObjects(const_cast<const OSObject **>(list), 1);
  }
  OSSafeReleaseNULL(page);
  OSSafeReleaseNULL(usage);
  OSSafeReleaseNULL(pair);
  service->setName(kind.name);
  if (service->product && service->usages && service->attach(provider)) {
    if (service->start(provider)) return service;
    service->detach(provider);
  }
  OSSafeReleaseNULL(service);
  return nullptr;
}

// 用到传感器的程序经由系统设置间隔，不用时设为 0
IOReturn Gts7lMotionService::setSystemProperties(OSDictionary *properties) {
  auto *number = properties ? OSDynamicCast(OSNumber, properties->getObject("ReportInterval")) : nullptr;
  if (number && number->unsigned32BitValue() != wanted()) {
    if (!wanted()) __atomic_store_n(&started, mach_absolute_time(), __ATOMIC_RELAXED);
    __atomic_store_n(&interval, number->unsigned32BitValue(), __ATOMIC_RELAXED);
    setProperty("ReportInterval", number);
    LOG("%s: interval %u us", kind->name, wanted());
  }
  return IOHIDEventService::setSystemProperties(properties);
}

void Gts7lMotionService::send(const uint8_t *bytes, size_t size) {
  OSObject *event = gts7l_event_with_bytes(bytes, size);
  if (!event) { LOG("%s: cannot create an event", kind->name); return; }
  // 系统会在自己的线程里打开和关闭服务，与发送事件在同一个工作循环里排队
  getWorkLoop()->runActionBlock(^IOReturn {
    dispatchEvent(reinterpret_cast<IOHIDEvent *>(event), 0);
    sent++;
    if ((sent & (sent - 1)) == 0) LOG("%s: %llu events", kind->name, sent);
    return kIOReturnSuccess;
  });
  event->release();
}

// 上面几个服务的父节点，给它们一个独立的工作循环
class Gts7lMotionController : public IOService {
  OSDeclareDefaultStructors(Gts7lMotionController)
  IOWorkLoop *loop = nullptr;
public:
  bool start(IOService *provider) override {
    loop = IOWorkLoop::workLoop();
    setName("gts7l-motion");
    setProperty("Built-In", kOSBooleanTrue);   // 各服务从这里复制
    setProperty("Transport", "SPU");
    return loop && IOService::start(provider);
  }
  void free() override { OSSafeReleaseNULL(loop); IOService::free(); }
  IOWorkLoop *getWorkLoop() const override { return loop; }
};
OSDefineMetaClassAndStructors(Gts7lMotionController, IOService)

namespace {
constexpr Gts7lMotionService::Kind facingKind = {"Tab S7 Orientation", 0x20, 0x8A, 0},
  vectorKinds[] = {{"Tab S7 Accelerometer", 0xFF00, 3, 10000}, {"Tab S7 Gyroscope", 0xFF00, 9, 10000}, {"Tab S7 Magnetometer", 0xFF00, 0xA, 20000}},
  lightKind = {"Tab S7 Light Sensor", 0xFF00, 4, 200000};
Gts7lMotionService *facing, *vectors[3], *light;
IOLock *lock;              // 保护下面的状态。样本可能来自几个线程
bool ready, simulated;      // simulated：gts7l-motion=2
struct motion_detector detector;
uint32_t sequence[MOTION_KINDS];
uint64_t facingSent, realSample;   // 毫秒

uint64_t milliseconds(uint64_t absolute) {
  uint64_t ns;
  absolutetime_to_nanoseconds(absolute, &ns);
  return ns / 1000000;
}

const char *name(enum motion_facing f) {
  static const char *const names[] = {"portrait", "upside down", "landscape left", "landscape right", "face up", "face down"};
  return f == FACING_UNKNOWN ? "unknown" : names[f - FACING_PORTRAIT];
}

// 已经换成苹果单位的读数。lock 里只更新状态、写好事件，放开以后才交给系统：工作循环可能正忙着，等它时不能挡住别的读数
void deliver(enum motion_kind kind, const int32_t fixed[3], uint64_t time) {
  struct { Gts7lMotionService *to; size_t size; uint8_t bytes[MOTION_EVENT_SIZE]; } events[2];
  unsigned count = 0;
  IOLockLock(lock);
  if (kind == MOTION_LIGHT) {
    if (light) { auto &e = events[count++]; e.to = light; e.size = motion_encode_light(static_cast<uint32_t>(max(fixed[0], 0)) >> 16, time, e.bytes); }
  } else if (vectors[kind]) {
    auto &e = events[count++];
    e.to = vectors[kind];
    e.size = motion_encode_vector(kind, fixed, sequence[kind]++, time, e.bytes);
  }
  if (kind == MOTION_ACCELEROMETER && facing) {
    const uint64_t now = milliseconds(time);
    const enum motion_facing changed = motion_detect(&detector, fixed, now);
    if (changed) LOG("%s", name(changed));
    // 系统可能在方向确定之后才开始听，所以要重复：开始听的十秒里每两秒一次，以后为了晚来的程序每十秒一次。没有程序在听（例如熄屏）时不发
    const uint64_t pause = now - milliseconds(facing->since()) < 10000 ? 2000 : 10000;
    if (changed || (detector.facing && facing->wanted() && now - facingSent >= pause)) {
      facingSent = now;
      auto &e = events[count++];
      e.to = facing;
      e.size = motion_encode_facing(detector.facing, time, e.bytes);
    }
  }
  IOLockUnlock(lock);
  for (unsigned i = 0; i < count; i++) events[i].to->send(events[i].bytes, events[i].size);
}

// 模拟的平板竖直拿着，屏幕略微后仰。从竖屏起每次逆时针转 90 度
unsigned quarter, burst;   // burst：还要送几个模拟的样本
void simulateLight() {
  static const uint16_t lux[4] = {400, 5, 8000, 60};
  const int32_t value[3] = {lux[quarter & 3] * FIXED_ONE, 0, 0};
  deliver(MOTION_LIGHT, value, mach_absolute_time());
}
void simulate() {
  static const int8_t directions[4][2] = {{0, -1}, {-1, 0}, {0, 1}, {1, 0}};
  const auto *d = directions[quarter & 3];
  const int32_t gravity[3] = {d[0] * (FIXED_ONE * 9 / 10), d[1] * (FIXED_ONE * 9 / 10), -FIXED_ONE * 43 / 100};
  deliver(MOTION_ACCELEROMETER, gravity, mach_absolute_time());
}

bool publish() {
  OSReturn status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
  if (status != kOSReturnSuccess) { LOG("IOHIDFamily unavailable (%x)", status); return false; }
  IOService *platform = IOService::getPlatform();
  auto *controller = OSTypeAlloc(Gts7lMotionController);
  if (!controller || !controller->init() || !controller->attach(platform) || !controller->start(platform)) { LOG("cannot start"); return false; }
  facing = Gts7lMotionService::publish(controller, facingKind);
  for (int i = 0; i < 3; i++) vectors[i] = Gts7lMotionService::publish(controller, vectorKinds[i]);
  light = Gts7lMotionService::publish(controller, lightKind);
  LOG("orientation %s, accelerometer %s, gyroscope %s, magnetometer %s, light %s", facing ? "published" : "FAILED", vectors[0] ? "published" : "FAILED",
      vectors[1] ? "published" : "FAILED", vectors[2] ? "published" : "FAILED", light ? "published" : "FAILED");
  return facing != nullptr;
}

void run(void *parameter, wait_result_t) {
  simulated = parameter != nullptr;
  uint32_t period = 20;
  PE_parse_boot_argn("gts7l-motion-period", &period, sizeof(period));
  if (!publish()) return;
  __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
  uint64_t turned = milliseconds(mach_absolute_time()), lit = 0;
  for (;;) {
    IOLockLock(lock);
    while (!simulated && !burst) IOLockSleep(lock, &burst, THREAD_UNINT);
    if (burst) burst--;
    const uint64_t now = milliseconds(mach_absolute_time());
    if (simulated && period && now - turned >= period * 1000ull) { turned = now; quarter++; }
    IOLockUnlock(lock);
    simulate();
    if (simulated && now - lit >= 200) { lit = now; simulateLight(); }
    IOSleep(20);
  }
}
}  // namespace

extern "C" void gts7l_motion_sample(enum motion_kind kind, const uint32_t value[3], uint64_t time) {
  int32_t fixed[3];
  // 模拟时不收真正的读数，否则两种方向混在一起
  if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE) || simulated || kind >= MOTION_KINDS) return;
  if (kind == MOTION_ACCELEROMETER) realSample = milliseconds(mach_absolute_time());
  motion_convert(kind, value, fixed);
  deliver(kind, fixed, time);
}

extern "C" uint32_t gts7l_motion_interval(enum motion_kind kind) {
  constexpr uint32_t slowest = 50000;
  if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE) || kind >= MOTION_KINDS) return 0;
  const auto *service = kind == MOTION_LIGHT ? light : vectors[kind];
  const uint32_t wanted = service ? service->wanted() : 0;
  // 屏幕方向由加速度计判断。两者都没有程序需要时（例如熄屏）让它停下
  if (kind == MOTION_ACCELEROMETER && facing->wanted()) return wanted ? min(wanted, slowest) : slowest;
  return wanted;
}

// 同时按下两个音量键（Gts7lTouch）。有真正的加速度计时不起作用
extern "C" void gts7l_motion_turn(void) {
  if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) { LOG("volume keys: off, set gts7l-motion"); return; }
  if (realSample && milliseconds(mach_absolute_time()) - realSample < 1000) return;
  IOLockLock(lock);
  quarter++;
  burst = 30;
  LOG("volume keys: turned to %u degrees", (quarter & 3) * 90);
  IOLockWakeup(lock, &burst, true);
  IOLockUnlock(lock);
}

// 由 Gts7lPlatform 在 bsd_init 里调用
extern "C" void gts7l_motion_start(void) {
  uint32_t mode = 0;
  thread_t thread;
  if (!PE_parse_boot_argn("gts7l-motion", &mode, sizeof(mode)) || !mode) return;
  lock = IOLockAlloc();
  if (lock && kernel_thread_start(run, reinterpret_cast<void *>(static_cast<uintptr_t>(mode == 2)), &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
