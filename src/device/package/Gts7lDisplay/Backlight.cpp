// SPDX-License-Identifier: MIT
// 背光。面板的亮度由面板芯片控制，命令经 DSI 控制器发送（PanelLink.c）。
// 系统通过一个名为 AppleARMBacklight 的服务调节亮度，这里提供这个服务。
//
// 启动参数
//   gts7l-backlight=1   只读取并记录两个 DSI 控制器的状态
//   gts7l-backlight=2   另外改变几次亮度，每次都从面板读回来核对。只用于测试
//   gts7l-backlight=3   把亮度调节交给系统。模拟器里没有面板，只记录系统的请求
//   gts7l-backlight=4   同 3，但告诉系统面板有多少尼特，系统也用尼特请求亮度。自动亮度需要这个：它的曲线以尼特计算，
//                       不知道面板的亮度时系统当作最高 1 尼特，亮度不随环境光变化
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>
#include "../Common/Registers.h"
#include "BacklightState.h"
#include "PanelLink.h"

#define LOG(format, ...) IOLog("Gts7lBacklight: " format "\n", ##__VA_ARGS__)

namespace {
constexpr uint64_t controllers[2] = {0xae94000, 0xae96000};
constexpr unsigned windowBytes = 0x400;
constexpr uint64_t longestFade = 5000000;      // 微秒
constexpr unsigned quietMs = 500;              // 这么久没有新的变化，就认为亮度已经稳定

Registers windows[2];
dsi_io links[2];
const OSMetaClass *identity;                   // 系统自带的 AppleARMBacklight 类

uint64_t microseconds() {
  uint64_t now, ns;
  clock_get_uptime(&now);
  absolutetime_to_nanoseconds(now, &ns);
  return ns / 1000;
}

uint32_t readRegister(void *window, uint32_t offset) { return static_cast<Registers *>(window)->read(offset); }
void writeRegister(void *window, uint32_t offset, uint32_t value) { static_cast<Registers *>(window)->write(offset, value); }
void delay(void *, unsigned us) { if (us >= 1000) IOSleep(us / 1000); else IODelay(us); }

const char *describe(dsi_result result) {
  static const char *const text[] = {"ok", "wrong controller version", "no picture", "wrong picture size", "busy", "not sent", "link error", "no answer"};
  return text[result];
}

// 映射两个控制器，记录状态。任何一个不符合预期就不使用
bool openLinks() {
  bool ok = true;
  for (unsigned i = 0; i < 2; i++) {
    if (!windows[i].adopt(mapPhysical(controllers[i], windowBytes, 0))) { LOG("link %u: cannot map", i); return false; }
    links[i] = {&windows[i], readRegister, writeRegister, delay};
    const Registers &r = windows[i];
    LOG("link %u: version %08x control %08x status %08x fifo %08x, video %08x active %08x %08x total %08x, cphy %08x", i, r.read(DSI_VERSION), r.read(DSI_CTRL),
        r.read(DSI_STATUS), r.read(DSI_FIFO_STATUS), r.read(DSI_VIDEO_CTRL), r.read(DSI_ACTIVE_H), r.read(DSI_ACTIVE_V), r.read(DSI_TOTAL), r.read(DSI_CPHY_MODE));
    LOG("link %u: command %08x length %x schedule %08x trigger %08x pattern %08x, interrupts %08x clock %08x %08x lanes %08x, errors %08x %08x %08x", i,
        r.read(DSI_DMA_CTRL), r.read(DSI_DMA_LENGTH), r.read(DSI_DMA_SCHEDULE), r.read(DSI_TRIGGER_CTRL), r.read(DSI_PATTERN_CTRL), r.read(DSI_INTERRUPTS),
        r.read(DSI_CLOCK_CTRL), r.read(DSI_CLOCK_STATUS), r.read(DSI_LANE_STATUS), r.read(DSI_ACK_ERROR), r.read(DSI_TIMEOUT), r.read(DSI_PHY_ERROR));
    // 命令通道忙会过去，其他结果再问也一样
    dsi_result result = dsi_check(&links[i]);
    unsigned tries = 0;
    for (; result == DSI_BUSY && tries < 50; tries++) { IOSleep(20); result = dsi_check(&links[i]); }
    if (tries) LOG("link %u: was busy, asked %u more times", i, tries);
    if (result != DSI_OK) { LOG("link %u: not usable, %s", i, describe(result)); ok = false; }
  }
  return ok;
}

// 面板的左右两半各有一个芯片，都要设置
enum Verbosity { Quiet, Errors, Everything };
dsi_result sendLevel(uint32_t level, Verbosity log) {
  dsi_result worst = DSI_OK;
  for (unsigned i = 0; i < 2; i++) {
    dsi_report report;
    dsi_result result = dsi_set_brightness(&links[i], level, &report);
    if (result != DSI_OK) worst = result;
    if (log == Everything || (log == Errors && result != DSI_OK))
      LOG("link %u: level %u %s, %u us, interrupts %08x, new errors fifo %x timeout %x ack %x phy %x", i, level, describe(result), report.waited,
          report.interrupts, report.fifo, report.timeout, report.ack, report.phy);
  }
  return worst;
}

// 读回亮度，只问第一个芯片
bool readLevel(uint32_t *level) {
  dsi_report report;
  dsi_result result = dsi_get_brightness(&links[0], level, &report);
  LOG("panel answered %08x: %s, level %u, %u us, interrupts %08x, new errors fifo %x timeout %x ack %x phy %x", report.answer, describe(result),
      result == DSI_OK ? *level : 0, report.waited, report.interrupts, report.fifo, report.timeout, report.ack, report.phy);
  return result == DSI_OK;
}

void test() {
  static const uint32_t levels[] = {BACKLIGHT_MAX, 20, BACKLIGHT_MAX, 20, BACKLIGHT_DEFAULT};
  uint32_t seen = 0;
  unsigned sent = 0, matched = 0;
  readLevel(&seen);
  for (uint32_t level : levels) {
    if (sendLevel(level, Everything) != DSI_OK) continue;
    sent++;
    if (readLevel(&seen) && seen == level) matched++;
    IOSleep(700);
  }
  LOG("test: %u of %zu levels sent, %u read back the same", sent, sizeof(levels) / sizeof(*levels), matched);
  for (unsigned i = 0; i < 2; i++) LOG("link %u: afterwards %s, control %08x status %08x fifo %08x", i, describe(dsi_check(&links[i])),
                                       windows[i].read(DSI_CTRL), windows[i].read(DSI_STATUS), windows[i].read(DSI_FIFO_STATUS));
}
}  // namespace

// ---- 交给系统的服务 ----

class Gts7lBacklight : public IOService {
  OSDeclareDefaultStructors(Gts7lBacklight)
  IOLock *lock;
  bool simulated, inNits;
  BacklightState state;
  uint64_t requests, sent;
  int64_t asked;                               // 系统最后一次请求的数值，只用于日志
  struct { bool open; uint32_t from; uint64_t begun, last, sent, slowest; } phase;   // 一段连续的变化，微秒

  static void run(void *self, wait_result_t) { static_cast<Gts7lBacklight *>(self)->work(); }
  void work();
  void rest(uint64_t most);
  void changed() { IOLockWakeup(lock, &state, true); }
  void publishLevel(uint32_t level);
  void publishNits();
  bool worthLogging() const { return requests <= 24 || !(requests & (requests - 1)); }

public:
  bool startWith(IOService *provider, bool withoutPanel, bool useNits);
  void setPower(bool on);
  IOReturn setProperties(OSObject *properties) override;
};
OSDefineMetaClassAndStructors(Gts7lBacklight, IOService)

// 系统按类名 AppleARMBacklight 查找背光服务，所以对外使用那个类的身份。不能有自己的成员
class Gts7lPublishedBacklight final : public Gts7lBacklight {
public:
  const OSMetaClass *getMetaClass() const override { return identity; }
};
static_assert(sizeof(Gts7lPublishedBacklight) == sizeof(Gts7lBacklight), "no members");

// iPadOS 17 从 IODisplayParameters 读取亮度的范围和当前值
void Gts7lBacklight::publishLevel(uint32_t level) {
  const struct { const char *name; uint32_t value; } entries[] = {{"min", BACKLIGHT_MIN}, {"max", BACKLIGHT_MAX}, {"value", level}};
  OSDictionary *brightness = OSDictionary::withCapacity(3), *all = OSDictionary::withCapacity(1);
  if (brightness && all) {
    for (const auto &entry : entries) {
      OSNumber *number = OSNumber::withNumber(entry.value, 32);
      if (number) brightness->setObject(entry.name, number);
      OSSafeReleaseNULL(number);
    }
    all->setObject("brightness", brightness);
    setProperty("IODisplayParameters", all);
  }
  OSSafeReleaseNULL(brightness);
  OSSafeReleaseNULL(all);
}

// CoreBrightness 的 DisplayCreateWithID 读取的属性，数值都是 16.16 格式。电流只用来估计耗电，这里没有实际数值，按与亮度成正比填写
void Gts7lBacklight::publishNits() {
  constexpr uint32_t most = BACKLIGHT_NITS << 16, least = static_cast<uint32_t>((static_cast<uint64_t>(most) * BACKLIGHT_MIN) / BACKLIGHT_MAX), current = 20 << 16;
  const struct { const char *name; uint32_t value; } entries[] = {
    {"lMaxProduct", most}, {"lMidProduct", most / 2}, {"lMinProduct", least}, {"lMaxPanel", most}, {"lMidPanel", most / 2}, {"lMinPanel", least},
    {"current-for-max-backlight", current}, {"current-for-mid-backlight", current / 2}, {"hardware-max-current-limit", current}};
  OSDictionary *all = OSDictionary::withCapacity(sizeof(entries) / sizeof(*entries));
  for (const auto &entry : entries) {
    OSNumber *number = OSNumber::withNumber(entry.value, 32);
    if (all && number) all->setObject(entry.name, number);
    OSSafeReleaseNULL(number);
  }
  if (all) setProperty("backlight-calibration-parameters", all);
  // 滑块从最左到最右均匀分成几段，每个端点是多少尼特。没有这个表，系统不接受这块屏幕。用平方曲线，接近眼睛的感觉
  constexpr uint32_t steps = 16;
  uint32_t slider[steps + 1];
  for (uint32_t i = 0; i <= steps; i++) slider[i] = least + static_cast<uint32_t>(static_cast<uint64_t>(most - least) * i * i / (steps * steps));
  OSData *table = OSData::withBytes(slider, sizeof(slider));
  if (table) setProperty("backlight-marketing-table", table);
  OSSafeReleaseNULL(table);
  setProperty("new-backlight-architecture", kOSBooleanTrue);
  OSSafeReleaseNULL(all);
}

bool Gts7lBacklight::startWith(IOService *provider, bool withoutPanel, bool useNits) {
  if (!(lock = IOLockAlloc())) return false;
  simulated = withoutPanel;
  if ((inNits = useNits)) publishNits();
  setName("backlight");
  setProperty("backlight-control", kOSBooleanTrue);
  setProperty("NativeSandboxGrantProcess", "backboardd,corebrightnessd");   // 这两个系统进程可以设置属性
  // 引导程序已经设过亮度（本机是 255），从它开始渐变
  uint32_t found = 0;
  if (!simulated && (!readLevel(&found) || found < BACKLIGHT_MIN || found > BACKLIGHT_MAX)) found = 0;
  state.panel = state.target = found;
  publishLevel(found ? found : static_cast<uint32_t>(BACKLIGHT_DEFAULT));
  thread_t thread;
  if (!attach(provider) || !start(provider) || kernel_thread_start(run, this, &thread) != KERN_SUCCESS) return false;
  thread_deallocate(thread);
  registerService();
  return true;
}

// 没有事可做时等下一次请求，most（微秒）不为 0 时最多等这么久。系统的渐变是每秒 60 次的小步，逐条记录太多：
// 每段变化结束后写一行，停在哪里，用了多久，发了多少条命令
void Gts7lBacklight::rest(uint64_t most) {
  if (!phase.open && !most) { IOLockSleep(lock, &state, THREAD_UNINT); return; }
  const bool settling = phase.open && (!most || most >= quietMs * 1000);
  uint64_t deadline;
  clock_interval_to_deadline(settling ? quietMs * 1000 : static_cast<uint32_t>(most), kMicrosecondScale, &deadline);
  if (IOLockSleepDeadline(lock, &state, deadline, THREAD_UNINT) != THREAD_TIMED_OUT || !settling) return;
  phase.open = false;
  LOG("settled: asked %lld%s, level %u%s, was %u, took %llu ms, %llu commands, slowest %llu us, %llu requests so far", inNits ? asked >> 16 : asked,
      inNits ? " nits" : "", state.panel, state.uncertain ? " (NOT accepted)" : "", phase.from, (phase.last - phase.begun) / 1000, phase.sent, phase.slowest,
      requests);
}

// 发送由单独的线程完成，系统的调用不用等面板
void Gts7lBacklight::work() {
  uint32_t reported = 0;                       // 告诉系统的数值，只在面板真正收到以后才改
  IOLockLock(lock);
  for (;;) {
    uint32_t level;
    uint64_t pause;
    if (state.expired(microseconds())) LOG("no picture since the brightness request, screen off again");
    const BacklightState::Step step = state.next(microseconds(), &level, &pause);
    if (step == BacklightState::Rest) {
      if (const uint32_t now = state.panel; now != BACKLIGHT_OFF && now != reported && !state.uncertain) {
        reported = now;
        IOLockUnlock(lock);
        publishLevel(now);
        IOLockLock(lock);
        continue;                              // 放开锁的时候可能来了新的请求
      }
      rest(pause);
      continue;
    }
    if (step == BacklightState::Wait) {
      uint64_t deadline;
      clock_interval_to_deadline(static_cast<uint32_t>(pause), kMicrosecondScale, &deadline);
      IOLockSleepDeadline(lock, &state, deadline, THREAD_UNINT);
      continue;
    }
    const uint64_t before = microseconds();
    if (!phase.open) phase = {true, state.panel, before, before, 0, 0};
    // 连着失败时每次的原因都一样，只记录开头几次
    const Verbosity log = sent < 4 ? Everything : state.failures <= BacklightState::quickTries ? Errors : Quiet;
    IOLockUnlock(lock);
    const dsi_result result = simulated ? DSI_OK : sendLevel(level, log);
    IOLockLock(lock);
    phase.last = microseconds();
    phase.sent++;
    phase.slowest = max(phase.slowest, phase.last - before);
    const unsigned failed = state.failures;
    state.finished(phase.last, level, result == DSI_OK);
    if (result == DSI_OK) sent++;
    if (result == DSI_OK && failed >= BacklightState::quickTries) LOG("the panel accepts commands again after %u failures, level %u", failed, level);
    if (state.failures == BacklightState::quickTries) LOG("the panel does not accept commands (%s), trying less often", describe(result));
    if (state.givenUp()) LOG("no level could be sent in %u attempts, waiting for the next request or screen change", state.failures);
  }
}

// 熄屏时关掉背光，亮屏时恢复成系统请求的亮度
void Gts7lBacklight::setPower(bool on) {
  IOLockLock(lock);
  const unsigned failed = state.failures;
  if (state.power(microseconds(), on)) {
    LOG("screen %s, brightness %u", on ? "on" : "off", state.target);
    if (on && state.late) LOG("%u requests of an older fade came after the screen went off, the last one %llu us later", state.late, state.latest);
    if (failed) LOG("trying again after %u failures", failed);
    changed();
  }
  IOLockUnlock(lock);
}

IOReturn Gts7lBacklight::setProperties(OSObject *properties) {
  auto *request = OSDynamicCast(OSDictionary, properties);
  if (!request) return kIOReturnBadArgument;
  auto *wanted = OSDynamicCast(OSNumber, request->getObject(inNits ? "brightness-nits" : "brightness"));
  auto *fade = OSDynamicCast(OSNumber, request->getObject("FadePeriod"));
  IOLockLock(lock);
  requests++;
  bool show = worthLogging();
  if (wanted) {
    int64_t value = static_cast<int32_t>(wanted->unsigned32BitValue());
    // 渐变时间是 16.16 格式的秒数
    uint64_t length = fade ? (static_cast<uint64_t>(fade->unsigned32BitValue()) * 1000000) >> 16 : 0;
    if (show) LOG("request %llu: brightness %lld%s, fade %llu ms, now %u, %llu sent", requests, inNits ? value >> 16 : value, inNits ? " nits" : "", length / 1000, state.panel,
                  sent);
    asked = value;
    if (state.request(microseconds(), inNits ? backlight_level_for_nits(value) : backlight_level(value), min(length, longestFade)))
      LOG("screen on, asked for brightness %u", state.target);
    changed();
  } else if (show) {
    // 其他属性只是附带的信息，不产生效果
    OSCollectionIterator *keys = OSCollectionIterator::withCollection(request);
    while (OSObject *key = keys ? keys->getNextObject() : nullptr)
      if (auto *name = OSDynamicCast(OSString, key)) {
        auto *number = OSDynamicCast(OSNumber, request->getObject(name));
        LOG("request %llu: %s %lld ignored", requests, name->getCStringNoCopy(), number ? static_cast<int64_t>(number->unsigned64BitValue()) : -1ll);
      }
    OSSafeReleaseNULL(keys);
  }
  IOLockUnlock(lock);
  return kIOReturnSuccess;
}

namespace {
unsigned level;
Gts7lBacklight *volatile published;

void publish(bool withoutPanel) {
  OSReturn status = OSKextLoadKextWithIdentifier("com.apple.driver.AppleARMPlatform");
  const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
  identity = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
  OSSafeReleaseNULL(name);
  if (!identity) { LOG("the system has no AppleARMBacklight class (%x)", status); return; }
  auto *service = new Gts7lPublishedBacklight;
  if (!service || !service->init() || !service->startWith(IOService::getPlatform(), withoutPanel, level >= 4)) { LOG("cannot publish"); return; }
  LOG("published as %s, id %llx, levels %u to %u%s", service->getMetaClass()->getClassName(), service->getRegistryEntryID(), BACKLIGHT_MIN, BACKLIGHT_MAX,
      withoutPanel ? ", no panel" : "");
  __atomic_store_n(&published, service, __ATOMIC_RELEASE);
}

// 显示控制器自己的帧计数（INTF_1，偏移来自本机设备树和 Linux 的 dpu_hw_intf.c），用来核对启动参数 vsync
void measureRefresh() {
  constexpr unsigned frameCount = 0xac, lineCount = 0xb0;
  Registers interface;
  if (!interface.adopt(mapPhysical(0xae6b800, 0x2b8))) return;
  uint32_t first = interface.read(frameCount);
  uint64_t begin = microseconds();
  IOSleep(1000);
  uint32_t frames = interface.read(frameCount) - first;
  uint64_t took = microseconds() - begin;
  LOG("panel: %u frames in %llu us, now at line %u", frames, took, interface.read(lineCount));
  interface.release();
}

void worker(void *, wait_result_t) {
  bool panel = isThisChip();
  if (!panel) LOG("not an SM8250");
  bool usable = panel && openLinks();
  if (usable && level == 2) test();
  if (level >= 3 && (usable || !panel)) publish(!panel);
  if (usable) measureRefresh();
  LOG("finished");
  thread_terminate(current_thread());
}
}  // namespace

// 由 Gts7lDisplay.cpp 在熄屏和亮屏时调用
extern "C" void gts7l_backlight_power(bool on) {
  if (Gts7lBacklight *service = __atomic_load_n(&published, __ATOMIC_ACQUIRE)) service->setPower(on);
}

// 由 Gts7lDisplay.cpp 在系统进程启动之前调用
extern "C" void gts7l_backlight_start(void) {
  thread_t thread;
  if (!PE_parse_boot_argn("gts7l-backlight", &level, sizeof(level)) || !level) return;
  if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
