// SPDX-License-Identifier: MIT
// 实体按键、电池、硬件时钟和温度。对电源管理芯片只读不写；充电芯片只有 gts7l-charge=2 时才写。
//
// 按键：电源键和音量下接在 PM8150 的 PON，音量上接在 PM8150L 的 3 号引脚，每 20 毫秒看一次，经触摸驱动发布的按键设备交给系统。
// 电池：MAX77705 里的电量计，每 10 秒读一次，作为 IOPMPowerSource 交给 powerd。有没有接电源每秒看一次。
// 充电：充电芯片的状态有变化时写进日志。默认不改它的设置，怎样充电由引导程序留下的决定。
// 时钟：PM8150 的 RTC 从上电开始计数，三星把它和真实时间的差存在别处，所以差值由启动参数给出。
// 温度：两组 TSENS，每秒读一次。芯片过热时逐档降低图形核心和处理器的最高频率，冷却后恢复。
// 每样一个线程，写记录的另有一个，哪个停住都不影响别的。
//
// 启动参数
//   gts7l-power=1        启用
//   gts7l-power=2        不接触硬件，发布一个 80% 的电池，并照常写 gts7l-health.txt（QEMU 测试用）
//   gts7l-power=2 gts7l-battery-test=N   同上，电量每 N 秒变一次，从 21% 用到 0，用来检查低电量提示和关机
//   gts7l-charge=1       按电池的温度、循环次数和电源能给的电流算出应当怎样设置充电芯片，写进日志，不改芯片
//   gts7l-charge=2       照这样设置，并每 10 秒给芯片的看门狗清零（没有在真机上试过，先不要用）
//   gts7l-clock=N        RTC 计数加上 N 等于 UTC 秒数
//   gts7l-health=1       每 2 秒把温度、电池和频率写进 /private/var/gts7l-health.txt 并落盘，用来查突然断电的原因
//   gts7l-health=N       2 到 60：仍然每 2 秒记一次，先攒在内存里，每 N 秒写一次，少打扰闪存
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <pexpert/pexpert.h>
#include "../Gts7lPlatform/KernelFile.h"
#include "../Gts7lTouch/I2cBus.h"
#include "PowerLogic.h"
#include "PowerOff.h"
#include "Spmi.h"
extern "C" {
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <sys/reboot.h>
#include <libkern/sysctl.h>
int reboot_kernel(int how, char *message);          // bsd/kern/kern_shutdown.c
}

#define LOG(format, ...) IOLog("Gts7lPower: " format "\n", ##__VA_ARGS__)

extern "C" void gts7l_buttons_start(void);          // Gts7lTouch
extern "C" void gts7l_buttons(uint8_t pressed);     // 同上，各位与 TouchReport.h 的 BUTTON_* 相同
extern "C" int gts7l_cpufreq_reduce(int rows);      // Gts7lPlatform，返回最多能降几档
extern "C" int gts7l_gpu_reduce(int levels);        // Gts7lGpu，同上，降不了时返回 0
extern "C" bool gts7l_gpu_follows(void);            // Gts7lGpu，降档有没有生效
extern "C" void clock_set_calendar_microtime(clock_sec_t seconds, clock_usec_t microseconds);

class Gts7lBattery : public IOPMPowerSource {
  OSDeclareDefaultStructors(Gts7lBattery)
public:
  void publish(const struct battery_state &state, bool connected, bool charging) {
    setBatteryInstalled(true);
    setExternalConnected(connected);
    setExternalChargeCapable(connected);
    setIsCharging(charging && state.percent < 100);
    setMaxCapacity(100);
    setCurrentCapacity(static_cast<unsigned>(state.percent));
    setVoltage(static_cast<unsigned>(state.millivolts));
    setAmperage(state.milliamps);
    setCycleCount(static_cast<unsigned>(state.cycles));
    setAtCriticalLevel(!state.percent);
    setProperty("FullyCharged", state.percent == 100);
    setProperty("Temperature", static_cast<unsigned long long>(state.tenths > 0 ? state.tenths * 10 : 0), 32);
    updateStatus();
  }
};
OSDefineMetaClassAndStructors(Gts7lBattery, IOPMPowerSource)

namespace {
// 几个线程共用的最新状态和待写的记录。lock 只在抄写时持有，温控不会因为别的线程在等磁盘或总线而停住
IOSimpleLock *lock;
struct health_sample latest = {0, 0, INT32_MIN, INT32_MIN, INT32_MIN, 0, {}, false};
struct health_ring samples;
uint32_t batteryRead;         // 电池的数据是什么时候读到的

template <typename Body> void locked(Body body) {
  const IOInterruptState state = IOSimpleLockLockDisableInterrupt(lock);
  body();
  IOSimpleLockUnlockEnableInterrupt(lock, state);
}

uint32_t uptime() {
  clock_sec_t seconds;
  clock_usec_t fraction;
  clock_get_system_microtime(&seconds, &fraction);
  return static_cast<uint32_t>(seconds);
}

// 只记录第 1、2、4、8…次，日志不会被刷屏
bool worthLogging(uint32_t count) { return (count & (count - 1)) == 0; }

bool launch(thread_continue_t function, void *parameter = nullptr) {
  thread_t thread;
  if (kernel_thread_start(function, parameter, &thread) != KERN_SUCCESS) return false;
  thread_deallocate(thread);
  return true;
}

// ---- 温度 ----

class Sensors {
  static constexpr unsigned statusBase = 0xa0;
  Registers groups[2];
  // 设备树里的顺序：第 0 组依次是常开区、14 个处理器、图形核心；第 1 组的 8 号是图形核心，1 和 6 号没有用途
  static void raise(int *hottest, int value) { if (value > *hottest) *hottest = value; }

public:
  bool start() { return groups[0].adopt(mapPhysical(0xc263000, 0x1000)) && groups[1].adopt(mapPhysical(0xc265000, 0x1000)); }
  // 传进来的初值是 INT32_MIN，一个有效的都没有时不变
  void read(int *cpu, int *gpu, int *other) {
    for (unsigned group = 0; group < 2; group++)
      for (unsigned i = 0; i < (group ? 9u : 16u); i++) {
        if (group && (i == 1 || i == 6)) continue;
        const int value = temperature_decode(groups[group].read(statusBase + 4 * i));
        raise(!group && i >= 1 && i <= 14 ? cpu : i == (group ? 8u : 15u) ? gpu : other, value);
      }
  }
};

// ---- 电池 ----

class FuelGauge {
  I2cBus bus;
  bool word(uint8_t at, uint16_t *value) {
    uint8_t data[2];
    if (!bus.transfer(FUEL_ADDRESS, &at, 1, data, sizeof(data))) return false;
    *value = static_cast<uint16_t>(data[0] | data[1] << 8);
    return true;
  }

public:
  // 设备树 i2c@980000：QUP 0 号组第 0 个引擎，引脚 28 和 29
  constexpr FuelGauge() : bus({0x980000, 0x014, 0x00c, 10, {28, 29}, -1}) {}
  bool start() { return bus.start(); }
  // 只有充电器没有回答时，*connected 保持原来的值，不当作拔掉了电源
  bool read(struct battery_state *state, bool *connected) {
    uint16_t soc, temperature, voltage, current, cycles;
    uint8_t at = CHARGER_INPUT_OK, input = 0;
    if (!word(FUEL_SOC, &soc) || !word(FUEL_TEMPERATURE, &temperature) || !word(FUEL_VOLTAGE, &voltage) || !word(FUEL_CURRENT, &current) ||
        !word(FUEL_CYCLES, &cycles)) return false;
    if (!battery_decode(soc, temperature, voltage, current, cycles, state)) {
      LOG("unlikely battery values %04x %04x %04x %04x", soc, temperature, voltage, current);
      return false;
    }
    if (bus.transfer(CHARGER_ADDRESS, &at, 1, &input, 1)) *connected = input & CHARGER_CONNECTED;
    return true;
  }
  // 只看有没有接电源，一次很短的读取
  bool plugged(bool *connected) {
    uint8_t at = CHARGER_INPUT_OK, input = 0;
    if (!bus.transfer(CHARGER_ADDRESS, &at, 1, &input, 1)) return false;
    *connected = input & CHARGER_CONNECTED;
    return true;
  }
  bool charger(uint8_t chip[CHARGER_COUNT], uint8_t port[PORT_COUNT]) {
    uint8_t first = CHARGER_FIRST, second = PORT_FIRST;
    return bus.transfer(CHARGER_ADDRESS, &first, 1, chip, CHARGER_COUNT) && bus.transfer(PORT_ADDRESS, &second, 1, port, PORT_COUNT);
  }
  bool set(const struct charge_write &w) {
    uint8_t message[2] = {w.at, 0}, now = 0;
    if (!bus.transfer(CHARGER_ADDRESS, message, 1, &now, 1)) return false;
    message[1] = static_cast<uint8_t>((now & ~w.mask) | w.value);
    if (!bus.transfer(CHARGER_ADDRESS, message, 2, nullptr, 0)) return false;
    // 清零看门狗的两位读回来不一定还是写进去的
    return w.at == 0xBD || (bus.transfer(CHARGER_ADDRESS, message, 1, &now, 1) && (now & w.mask) == w.value);
  }
  uint32_t error() const { return bus.lastError; }
};

// 充电芯片的状态有变化时记一行，后面是原始数值，用来核对换算
void showCharger(FuelGauge &gauge, struct charger_state *before) {
  uint8_t values[CHARGER_COUNT + PORT_COUNT];
  struct charger_state now = {};
  if (!gauge.charger(values, values + CHARGER_COUNT)) return;
  charger_decode(values, values + CHARGER_COUNT, &now);
  if (memcmp(&now, before, sizeof(now)) == 0) return;
  *before = now;
  char text[3 * sizeof(values) + 1] = {};
  for (unsigned i = 0; i < sizeof(values); i++) snprintf(text + 3 * i, 4, " %02x", values[i]);
  LOG("charger: %s, charging %s, phase %d, input %d of %d mA, battery up to %d mA and %d mV, watchdog %s;%s", now.connected ? "powered" : "no power",
      now.enabled ? "on" : "off", now.phase, now.input, now.offered, now.charge, now.cutoff, now.expired ? "EXPIRED" : now.watchdog ? "on" : "off", text);
}

// 按电池现在的情况设置充电。每次读到电池以后调用；读不到就不会调用，芯片的看门狗到时候会停止充电
void manageCharger(FuelGauge &gauge, const struct battery_state &battery, struct charge_plan *plan, unsigned level) {
  uint8_t values[CHARGER_COUNT + PORT_COUNT];
  struct charger_state now = {};
  struct charge_write writes[CHARGE_WRITES];
  if (!level || !gauge.charger(values, values + CHARGER_COUNT)) return;
  charger_decode(values, values + CHARGER_COUNT, &now);
  const struct charge_plan before = *plan;
  charge_update(plan, &now, &battery);
  const unsigned count = charge_writes(plan, values, writes);
  if (memcmp(&before, plan, sizeof(before)) != 0)
    LOG("charge plan at %d, %d cycles: %s, input %d mA, battery %d mA up to %d mV, %u registers%s", battery.tenths, battery.cycles, plan->on ? "on" : plan->full ? "full" : "off", plan->input,
        plan->charge, plan->cutoff, count, level < 2 ? ", nothing written" : "");
  static uint32_t failures;
  for (unsigned i = 0; i < count && level >= 2; i++) {
    if (gauge.set(writes[i])) continue;
    if (worthLogging(++failures)) LOG("charger register %02x NOT set, %u times so far, bus status %08x", writes[i].at, failures, gauge.error());
    return;      // 看门狗也不清零：设置不对时宁可停止充电
  }
}

// 系统宣布过关机，或者已经调用了 reboot
bool systemStopping() {
  int stopping = 0;
  size_t size = sizeof(stopping);
  return kernel_sysctlbyname("kern.willshutdown", &stopping, &size, nullptr, 0) == 0 && stopping;
}

// 系统没有理会耗尽的电池时由内核关机：通知系统、结束进程、卸载所有卷，再断电。系统自己已经开始关机时不插手，那条路有自己的期限
void stopNow(void *, wait_result_t) {
  static char reason[] = "the battery is empty";
  if (systemStopping()) return LOG("the system is already shutting down");
  LOG("the battery is empty and the system does not react, shutting down");
  LOG("shutting down returned %d", reboot_kernel(RB_HALT, reason));
}
// 每次读到电量之后调用。没有成功时过一会儿会再来
void guardBattery(struct battery_guard *guard, int percent) {
  if (battery_must_stop(guard, percent, uptime(), systemStopping()) && !launch(stopNow)) LOG("no thread to shut down with, trying again");
}

Gts7lBattery *publishBattery(const struct battery_state &state, bool connected, bool charging) {
  auto *source = OSTypeAlloc(Gts7lBattery);
  if (!source || !source->init() || !source->attach(IOService::getPlatform())) { OSSafeReleaseNULL(source); return nullptr; }
  source->publish(state, connected, charging);
  source->registerService();
  return source;
}

// ---- 记录 ----

struct lease health;          // 写文件的权利，关机时收回
unsigned batch;               // 攒够几条写一次，0 表示不记录
bool lastCall;                // 要关机了，不够一批也写
enum LastBatch : uint8_t { pending, complete, missing } lastBatch;

// 每条记录 128 字节，接着上一条写，写完落盘
class HealthFile {
  static constexpr int lineBytes = 128;
  struct health_sample taken[HEALTH_SAMPLES] = {};
  char text[HEALTH_SAMPLES * lineBytes + 1] = {};
  off_t at = 0;

  uint32_t failures = 0;

public:
  // 写出现在攒着的。数据卷还没有挂载等原因写不成时返回 false，记录留着下次写
  bool write() {
    uint64_t from = 0, lost = 0;
    unsigned count = 0;
    locked([&] { count = health_peek(&samples, taken, HEALTH_SAMPLES, &from); lost = samples.lost; });
    for (unsigned i = 0; i < count; i++) {
      const struct health_sample &s = taken[i];
      char *line = text + i * lineBytes, old[24] = "", gone[32] = "";
      if (s.battery_age > 30) scnprintf(old, sizeof(old), " %u s old", s.battery_age);
      if (lost) scnprintf(gone, sizeof(gone), " lost %llu", lost);
      const int used = scnprintf(line, lineBytes + 1, "%4u s  cpu %d gpu %d other %d (0.1 C)  reduced %d  battery %d%% %d mV %d mA %d (0.1 C)%s%s%s", s.second, s.cpu, s.gpu, s.other,
                                 s.reduced, s.battery.percent, s.battery.millivolts, s.battery.milliamps, s.battery.tenths, s.powered ? " powered" : "", old, gone);
      memset(line + used, ' ', static_cast<size_t>(lineBytes - used));
      line[lineBytes - 1] = '\n';
    }
    if (!count) return true;
    const int error = gts7l_file_write("/private/var/gts7l-health.txt", text, count * lineBytes, at);
    if (error) {                           // 下次从同一个位置重写，不会重复。打不开（负数）多半是数据卷还没有挂载
      if (error > 0 && worthLogging(++failures)) LOG("cannot write the health records (%d), %u times", error, failures);
      return false;
    }
    at += count * lineBytes;
    locked([&] { health_written(&samples, from, count); });
    return true;
  }
};

void writeHealth(void *, wait_result_t) {
  static HealthFile file;
  uint64_t retry = 0;                      // 上一次没有写成，到这时再试
  for (;;) {
    bool enough = false, last = false;
    locked([&] {
      last = lastCall;
      enough = last || (samples.next - samples.first >= batch && mach_absolute_time() >= retry);
      if (enough) return;
      if (samples.next - samples.first >= batch) assert_wait_deadline(&samples, THREAD_UNINT, retry);
      else assert_wait(&samples, THREAD_UNINT);
    });
    if (!enough) { thread_block(THREAD_CONTINUE_NULL); continue; }
    if (!lease_enter(&health)) return;     // 已经开始关机
    const bool written = file.write();
    lease_leave(&health);
    if (last) { __atomic_store_n(&lastBatch, written ? complete : missing, __ATOMIC_SEQ_CST); return; }
    if (!written) clock_interval_to_deadline(2, kSecondScale, &retry);
  }
}

void startHealth() {
  uint32_t seconds = 0;
  if (!PE_parse_boot_argn("gts7l-health", &seconds, sizeof(seconds)) || !seconds) return;
  batch = max(1u, min(seconds, 60u) / 2);
  if (!launch(writeHealth)) batch = 0;
}

// 每 2 秒调用一次，只抄进内存，不等磁盘
void recordHealth() {
  if (!batch) return;
  bool enough = false;
  locked([&] {
    latest.second = uptime();
    latest.battery_age = batteryRead ? latest.second - batteryRead : 0;
    health_push(&samples, &latest);
    enough = samples.next - samples.first >= batch;
  });
  if (enough) thread_wakeup(&samples);
}

// ---- 线程 ----

void watchButtons(void *parameter, wait_result_t) {
  auto *spmi = static_cast<Spmi *>(parameter);
  const int power = spmi->channel(0, 0x08), pins = spmi->channel(4, 0xc2);
  struct button_filter filter = {};
  LOG("buttons on channels %d and %d", power, pins);
  powerOffStart(spmi, power);
  if (power < 0 || pins < 0) return;
  for (;; IOSleep(20)) {
    uint32_t state = 0, up = 0;
    uint8_t pressed;
    if (!pmicEnter()) return;
    const bool good = spmi->read(power, 0x10, 1, &state) && spmi->read(pins, 0x08, 1, &up);
    pmicLeave();
    // PON 的实时状态：0 位电源键，1 位音量下；引脚低电平表示按下
    const uint8_t sample = static_cast<uint8_t>((state & 1 ? 2 : 0) | (state & 2 ? 8 : 0) | (up & 1 ? 0 : 4));
    if (good ? buttons_changed(&filter, sample, &pressed) : buttons_missed(&filter, &pressed)) {
      LOG("buttons %x%s", pressed, good ? "" : ", cannot read them any more");
      gts7l_buttons(pressed);
    }
  }
}

// 只读温度和降频，不碰磁盘、I2C 和电源服务，它们再慢也不耽误保护
void watchHeat(void *, wait_result_t) {
  static Sensors sensors;
  struct throttle throttle = {};
  const bool sensing = sensors.start();
  const int limit = gts7l_cpufreq_reduce(0);
  LOG("temperature sensors %s, %d rows to reduce", sensing ? "ready" : "unavailable", limit);
  uint64_t period, millisecond, before = 0, longest = 0;
  clock_interval_to_absolutetime_interval(1, kSecondScale, &period);
  clock_interval_to_absolutetime_interval(1, kMillisecondScale, &millisecond);
  uint64_t due = mach_absolute_time();
  for (uint32_t second = 0;; second++) {
    const uint64_t now = mach_absolute_time();
    if (before) longest = max(longest, now - before);
    before = now;
    struct health_sample s = {};
    s.cpu = s.gpu = s.other = INT32_MIN;
    if (sensing) sensors.read(&s.cpu, &s.gpu, &s.other);
    // 图形核心热时先降它自己。它降不了、暂时没有降下来，或者降到底仍然热，再连处理器一起降。能不能降要等它启动完才知道，所以每次都问
    const int rows = throttle.rows, levels = throttle.gpu, most = gts7l_gpu_reduce(levels);
    if (throttle_gpu(&throttle, s.gpu, most) != levels) {
      gts7l_gpu_reduce(throttle.gpu);
      if (!levels || !throttle.gpu) LOG("gpu %d, its speed reduced by %d levels", s.gpu, throttle.gpu);
    }
    s.reduced = throttle_step(&throttle, s.cpu, throttle.gpu < most && gts7l_gpu_follows() ? INT32_MIN : s.gpu, s.other, limit);
    if (s.reduced != rows) {
      gts7l_cpufreq_reduce(s.reduced);
      if (!rows || !s.reduced) LOG("cpu %d gpu %d other %d, reduced by %d rows%s", s.cpu, s.gpu, s.other, s.reduced, throttle.blind ? ", the cpu temperature is unknown" : "");
    }
    locked([&] { latest.cpu = s.cpu; latest.gpu = s.gpu; latest.other = s.other; latest.reduced = s.reduced; s = latest; });
    if (second % 2 == 0) recordHealth();
    if (second % 10 == 0) {
      LOG("cpu %d gpu %d other %d, battery %d%% %d mV %d mA %d%s, sampled every %llu ms or less", s.cpu, s.gpu, s.other, s.battery.percent, s.battery.millivolts, s.battery.milliamps,
          s.battery.tenths, s.powered ? ", powered" : "", longest / millisecond);
      longest = 0;
    }
    due = next_tick(due, mach_absolute_time(), period);
    clock_delay_until(due);
  }
}

void watchBattery(void *, wait_result_t) {
  static FuelGauge gauge;
  struct battery_tracker tracker = {};
  struct battery_guard guard = {};
  struct charger_state charger = {};
  struct charge_plan plan = {CHARGE_NORMAL, false, false, 0, 0, 0};
  unsigned chargeLevel = 0;
  PE_parse_boot_argn("gts7l-charge", &chargeLevel, sizeof(chargeLevel));
  Gts7lBattery *source = nullptr;
  uint32_t failures = 0;
  const bool measuring = gauge.start();
  LOG("fuel gauge bus %s", measuring ? "ready" : "unavailable");
  if (!measuring) return;
  for (unsigned second = 0;; second++, IOSleep(1000)) {
    struct battery_state state;
    bool connected = tracker.connected;
    // 插上或拔掉马上告诉系统，其余的每 10 秒读一次
    const bool changed = gauge.plugged(&connected) && connected != tracker.connected;
    if (second % 10 && !changed) continue;
    showCharger(gauge, &charger);
    if (!gauge.read(&state, &connected)) {
      // 系统继续显示上一次的数值，记录里会注明是多久以前的
      if (worthLogging(++failures)) LOG("cannot read the fuel gauge, %u times in a row, bus status %08x", failures, gauge.error());
      continue;
    }
    failures = 0;
    const bool charging = tracker.charging;
    battery_track(&tracker, &state, connected, uptime());
    manageCharger(gauge, state, &plan, chargeLevel);
    if (tracker.charging != charging) LOG("%s, %d mA", tracker.charging ? "charging" : connected ? "powered but not charging" : "on battery", state.milliamps);
    if (!state.percent) LOG("the battery is empty at %d mV, the system should shut down", state.millivolts);
    locked([&] { latest.battery = state; latest.powered = connected; batteryRead = uptime(); });
    if (source) source->publish(state, connected, tracker.charging);
    else source = publishBattery(state, connected, tracker.charging);
    guardBattery(&guard, state.percent);
  }
}

// 不接触硬件。gts7l-battery-test 给出每一步几秒，不给时电量一直是 80%
void simulateBattery() {
  unsigned seconds = 0;
  PE_parse_boot_argn("gts7l-battery-test", &seconds, sizeof(seconds));
  struct battery_state state;
  struct battery_guard guard = {};
  bool connected = true;
  battery_decode(0x5000, 0x1900, 0xC800, 0, 0, &state);
  auto *source = publishBattery(state, connected, connected);
  LOG("test battery %s, %u s for each step", source ? "published" : "FAILED", seconds);
  locked([&] { latest.battery = state; latest.powered = connected; batteryRead = uptime(); });
  startHealth();
  for (unsigned second = 0; source && (batch || seconds); second++, IOSleep(1000)) {
    if (seconds && second % seconds == 0) {
      battery_script(second / seconds, &state, &connected);
      source->publish(state, connected, connected);
      if (state.percent || !guard.empty) LOG("test battery %d%%%s", state.percent, connected ? ", powered" : "");
      locked([&] { latest.battery = state; latest.powered = connected; batteryRead = uptime(); });
      guardBattery(&guard, state.percent);
    }
    if (second % 2 == 0) recordHealth();
  }
}

struct ClockSource { Spmi spmi; int channel; };
bool readClock(void *source, uint32_t *counter) {
  auto *clock = static_cast<ClockSource *>(source);
  return clock->spmi.read(clock->channel, 0x48, 4, counter);
}

void setClock(uint32_t offset) {
  ClockSource clock;
  uint32_t counter = 0;
  if (!clock.spmi.start()) return LOG("no access to the clock");
  clock.channel = clock.spmi.channel(0, 0x60);
  if (!clock_counter(readClock, &clock, &counter)) return LOG("cannot read the clock, the time is not set");
  const uint64_t seconds = clock_seconds(counter, offset);
  LOG("clock counter %u, offset %u: %s", counter, offset, seconds ? "set" : "not used");
  if (seconds) clock_set_calendar_microtime(static_cast<clock_sec_t>(seconds), 0);
}

void run(void *parameter, wait_result_t) {
  static Spmi spmi;
  if (!parameter) return simulateBattery();
  if (!isThisChip()) return;
  startHealth();
  launch(watchHeat);
  launch(watchBattery);
  if (!spmi.start()) return LOG("no access to the power chip");
  gts7l_buttons_start();
  launch(watchButtons, &spmi);
}
}  // namespace

// 关机停住时由 Gts7lPlatform 调用：还能不能再等。返回 enum battery_supply，不能在中断里调用
extern "C" int gts7l_battery_supply(void) {
  if (!lock) return SUPPLY_UNKNOWN;
  struct battery_state state;
  bool powered;
  uint32_t read;
  locked([&] { state = latest.battery; powered = latest.powered; read = batteryRead; });
  return battery_supply(&state, powered, read ? static_cast<int>(uptime() - read) : -1);
}

// 关机时由 Gts7lPlatform 调用，可以重复调用，不能在中断里调用。先把不够一批的也写完，从此不再开始写状态记录，文件已经关闭。
// 返回是否在这么多毫秒内写完；没有写完时文件还开着，数据卷不能卸载
extern "C" bool gts7l_health_stop(unsigned milliseconds) {
  uint64_t deadline;
  clock_interval_to_deadline(milliseconds, kMillisecondScale, &deadline);
  if (batch) {
    locked([&] { lastCall = true; });
    thread_wakeup(&samples);
    while (__atomic_load_n(&lastBatch, __ATOMIC_SEQ_CST) == pending && mach_absolute_time() < deadline) IOSleep(5);
  }
  lease_close(&health);
  while (!lease_idle(&health) && mach_absolute_time() < deadline) IOSleep(5);
  const bool idle = lease_idle(&health);
  if (batch) LOG("health records %s", lastBatch == complete ? "complete" : idle ? "stopped, the last ones are missing" : "still being written");
  return idle;
}

// 由 Gts7lPlatform 在 bsd_init 里调用
extern "C" void gts7l_power_start(void) {
  uint32_t mode = 0;
  if (PE_parse_boot_argn("gts7l-power", &mode, sizeof(mode)) && mode && (lock = IOSimpleLockAlloc())) launch(run, reinterpret_cast<void *>(static_cast<uintptr_t>(mode == 1)));
}

// 内核初始化日历之后、launchd 启动之前调用（data-volume.patch）。更早设置会被内核的日历初始化覆盖
extern "C" void gts7l_clock_start(void) {
  uint32_t offset = 0;
  if (PE_parse_boot_argn("gts7l-clock", &offset, sizeof(offset)) && offset && isThisChip()) setClock(offset);
}
