// SPDX-License-Identifier: MIT
// 实体按键、电池、硬件时钟和温度。对电源管理芯片和充电芯片只读不写。
//
// 按键：电源键和音量下接在 PM8150 的 PON，音量上接在 PM8150L 的 3 号引脚，每 20 毫秒看一次，经触摸驱动发布的按键设备交给系统。
// 电池：MAX77705 里的电量计，每 10 秒读一次，作为 IOPMPowerSource 交给 powerd。
// 时钟：PM8150 的 RTC 从上电开始计数，三星把它和真实时间的差存在别处，所以差值由启动参数给出。
// 温度：两组 TSENS，每秒读一次。处理器过热时逐档降低最高频率，冷却后恢复。
//
// 启动参数
//   gts7l-power=1        启用
//   gts7l-power=2        不接触硬件，发布一个 80% 的电池，并照常写 gts7l-health.txt（QEMU 测试用）
//   gts7l-clock=N        RTC 计数加上 N 等于 UTC 秒数
//   gts7l-health=1       每 2 秒把温度、电池和频率写进 /private/var/gts7l-health.txt 并落盘，用来查突然断电的原因
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <pexpert/pexpert.h>
#include "../Gts7lTouch/I2cBus.h"
#include "PowerLogic.h"
#include "PowerOff.h"
#include "Spmi.h"
extern "C" {
#include <kern/clock.h>
#include <sys/fcntl.h>
#include <sys/ubc.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
}

#define LOG(format, ...) IOLog("Gts7lPower: " format "\n", ##__VA_ARGS__)

extern "C" void gts7l_buttons(uint8_t pressed);     // Gts7lTouch，各位与 TouchReport.h 的 BUTTON_* 相同
extern "C" int gts7l_cpufreq_reduce(int rows);      // Gts7lPlatform，返回最多能降几档
extern "C" void clock_set_calendar_microtime(clock_sec_t seconds, clock_usec_t microseconds);

class Gts7lBattery : public IOPMPowerSource {
  OSDeclareDefaultStructors(Gts7lBattery)
public:
  void publish(const struct battery_state &state, bool connected) {
    setBatteryInstalled(true);
    setExternalConnected(connected);
    setExternalChargeCapable(connected);
    setIsCharging(connected && state.percent < 100);
    setMaxCapacity(100);
    setCurrentCapacity(static_cast<unsigned>(state.percent));
    setVoltage(static_cast<unsigned>(state.millivolts));
    setAmperage(state.milliamps);
    setCycleCount(static_cast<unsigned>(state.cycles));
    setProperty("FullyCharged", state.percent == 100);
    setProperty("Temperature", static_cast<unsigned long long>(state.tenths > 0 ? state.tenths * 10 : 0), 32);
    updateStatus();
  }
};
OSDefineMetaClassAndStructors(Gts7lBattery, IOPMPowerSource)

namespace {
struct battery_state battery;
bool connected, batteryKnown;
int cpuHottest = INT32_MIN, gpuHottest = INT32_MIN, otherHottest = INT32_MIN, reduced;

uint32_t uptime() {
  clock_sec_t seconds;
  clock_usec_t fraction;
  clock_get_system_microtime(&seconds, &fraction);
  return static_cast<uint32_t>(seconds);
}

// ---- 温度 ----

class Sensors {
  static constexpr unsigned statusBase = 0xa0;
  Registers groups[2];
  // 设备树里的顺序：第 0 组依次是常开区、14 个处理器、图形核心；第 1 组的 8 号是图形核心，1 和 6 号没有用途
  static void raise(int *hottest, int value) { if (value > *hottest) *hottest = value; }

public:
  bool start() { return groups[0].adopt(mapPhysical(0xc263000, 0x1000)) && groups[1].adopt(mapPhysical(0xc265000, 0x1000)); }
  void read() {
    int cpu = INT32_MIN, gpu = INT32_MIN, other = INT32_MIN;
    for (unsigned group = 0; group < 2; group++)
      for (unsigned i = 0; i < (group ? 9u : 16u); i++) {
        if (group && (i == 1 || i == 6)) continue;
        const int value = temperature_decode(groups[group].read(statusBase + 4 * i));
        raise(!group && i >= 1 && i <= 14 ? &cpu : i == (group ? 8u : 15u) ? &gpu : &other, value);
      }
    cpuHottest = cpu, gpuHottest = gpu, otherHottest = other;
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
  bool read() {
    uint16_t soc, temperature, voltage, current, cycles;
    uint8_t at = CHARGER_INPUT_OK, input = 0;
    struct battery_state next;
    if (!word(FUEL_SOC, &soc) || !word(FUEL_TEMPERATURE, &temperature) || !word(FUEL_VOLTAGE, &voltage) || !word(FUEL_CURRENT, &current) ||
        !word(FUEL_CYCLES, &cycles)) return false;
    if (!battery_decode(soc, temperature, voltage, current, cycles, &next)) {
      LOG("unlikely battery values %04x %04x %04x %04x", soc, temperature, voltage, current);
      return false;
    }
    if (!bus.transfer(CHARGER_ADDRESS, &at, 1, &input, 1)) input = 0;
    battery = next;
    connected = input & CHARGER_CONNECTED;
    batteryKnown = true;
    return true;
  }
  uint32_t error() const { return bus.lastError; }
};

Gts7lBattery *publishBattery() {
  auto *source = OSTypeAlloc(Gts7lBattery);
  if (!source || !source->init() || !source->attach(IOService::getPlatform())) { OSSafeReleaseNULL(source); return nullptr; }
  source->publish(battery, connected);
  source->registerService();
  return source;
}

// ---- 记录 ----

// 每条记录 128 字节，接着上一条写，写完落盘。突然断电时，最后一条就是断电前 2 秒之内的状态。
// 每次写完都要关闭文件：vnode_open 得到的引用不放开，关机时卸载数据卷会一直等它（vnode_drain 没有期限）
class Health {
  static constexpr int lineBytes = 128;
  off_t at = 0;

public:
  void write() {
    vfs_context_t context = vfs_context_kernel();
    vnode_t file = nullptr;
    if (vnode_open("/private/var/gts7l-health.txt", O_CREAT | FWRITE, 0644, VNODE_LOOKUP_NOFOLLOW, &file, context)) return;
    if (!at) { // vnode_open 不处理 O_TRUNC，不清空会留下上一次的内容
      struct vnode_attr attributes;
      VATTR_INIT(&attributes);
      VATTR_SET(&attributes, va_data_size, 0);
      vnode_setattr(file, &attributes, context);
    }
    char line[lineBytes + 1];
    int used = scnprintf(line, sizeof(line), "%4u s  cpu %d gpu %d other %d (0.1 C)  reduced %d  battery %d%% %d mV %d mA %d (0.1 C)%s", uptime(), cpuHottest, gpuHottest,
                         otherHottest, reduced, battery.percent, battery.millivolts, battery.milliamps, battery.tenths, connected ? " powered" : "");
    memset(line + used, ' ', static_cast<size_t>(lineBytes - used));
    line[lineBytes - 1] = '\n';
    int left = 0;
    if (vn_rdwr(UIO_WRITE, file, line, lineBytes, at, UIO_SYSSPACE, IO_NODELOCKED | IO_SYNC, vfs_context_ucred(context), &left, vfs_context_proc(context)) == 0 && !left) {
      at += lineBytes;
      VNOP_IOCTL(file, F_FULLFSYNC, nullptr, 0, context);
    }
    vnode_close(file, FWRITE, context);
  }
};

// ---- 线程 ----

void watchButtons(void *parameter, wait_result_t) {
  auto *spmi = static_cast<Spmi *>(parameter);
  const int power = spmi->channel(0, 0x08), pins = spmi->channel(4, 0xc2);
  struct button_filter filter = {};
  LOG("buttons on channels %d and %d", power, pins);
  powerOffStart(spmi, power);
  if (power < 0 || pins < 0) return;
  for (; !powerOffStopping(); IOSleep(20)) {
    uint32_t state, up;
    uint8_t pressed;
    if (!spmi->read(power, 0x10, 1, &state) || !spmi->read(pins, 0x08, 1, &up)) continue;
    // PON 的实时状态：0 位电源键，1 位音量下；引脚低电平表示按下
    const uint8_t sample = static_cast<uint8_t>((state & 1 ? 2 : 0) | (state & 2 ? 8 : 0) | (up & 1 ? 0 : 4));
    if (buttons_changed(&filter, sample, &pressed)) { LOG("buttons %x", pressed); gts7l_buttons(pressed); }
  }
}

bool recording() {
  uint32_t record = 0;
  return PE_parse_boot_argn("gts7l-health", &record, sizeof(record)) && record;
}

void watchPower(void *, wait_result_t) {
  static Sensors sensors;
  static FuelGauge gauge;
  static Health health;
  const bool record = recording();
  const bool sensing = sensors.start(), measuring = gauge.start();
  Gts7lBattery *source = nullptr;
  const int limit = gts7l_cpufreq_reduce(0);
  LOG("temperature sensors %s, fuel gauge bus %s, %d rows to reduce", sensing ? "ready" : "unavailable", measuring ? "ready" : "unavailable", limit);
  for (uint32_t second = 0;; second++, IOSleep(1000)) {
    if (sensing) {
      sensors.read();
      const int rows = cpuHottest == INT32_MIN ? reduced : throttle_rows(reduced, cpuHottest, limit);
      if (rows != reduced) { gts7l_cpufreq_reduce(rows); if (!reduced || !rows) LOG("cpu %d, reduced by %d rows", cpuHottest, rows); reduced = rows; }
    }
    if (measuring && second % 10 == 0) {
      if (!gauge.read()) { if (second < 60) LOG("cannot read the fuel gauge, bus status %08x", gauge.error()); }
      else if (source) source->publish(battery, connected);
      else source = publishBattery();
    }
    if (second % 10 == 0)
      LOG("cpu %d gpu %d other %d, battery %d%% %d mV %d mA %d%s", cpuHottest, gpuHottest, otherHottest, battery.percent, battery.millivolts, battery.milliamps, battery.tenths,
          connected ? ", powered" : "");
    if (record && second % 2 == 0) health.write();
  }
}

void setClock(uint32_t offset) {
  Spmi spmi;
  uint32_t counter = 0, again = 0;
  if (!spmi.start()) return LOG("no access to the clock");
  const int channel = spmi.channel(0, 0x60);
  // 四个字节不是同时读出的，两次相同才算数
  for (int i = 0; i < 5; i++)
    if (spmi.read(channel, 0x48, 4, &counter) && spmi.read(channel, 0x48, 4, &again) && counter == again) break;
  const uint64_t seconds = counter == again ? clock_seconds(counter, offset) : 0;
  LOG("clock counter %u, offset %u: %s", counter, offset, seconds ? "set" : "not used");
  if (seconds) clock_set_calendar_microtime(static_cast<clock_sec_t>(seconds), 0);
}

void launch(thread_continue_t function, void *parameter) {
  thread_t thread;
  if (kernel_thread_start(function, parameter, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}

void run(void *parameter, wait_result_t) {
  static Spmi spmi;
  if (!parameter) {
    battery_decode(0x5000, 0x1900, 0xC800, 0, 0, &battery);
    connected = true;
    LOG("test battery %s", publishBattery() ? "published" : "FAILED");
    static Health health;
    while (recording()) { health.write(); IOSleep(2000); }
    return;
  }
  if (!isThisChip()) return;
  if (!spmi.start()) return LOG("no access to the power chip");
  launch(watchButtons, &spmi);
  launch(watchPower, nullptr);
}
}  // namespace

// 由 Gts7lPlatform 在 bsd_init 里调用
extern "C" void gts7l_power_start(void) {
  uint32_t mode = 0;
  if (PE_parse_boot_argn("gts7l-power", &mode, sizeof(mode)) && mode) launch(run, reinterpret_cast<void *>(static_cast<uintptr_t>(mode == 1)));
}

// 内核初始化日历之后、launchd 启动之前调用（data-volume.patch）。更早设置会被内核的日历初始化覆盖
extern "C" void gts7l_clock_start(void) {
  uint32_t offset = 0;
  if (PE_parse_boot_argn("gts7l-clock", &offset, sizeof(offset)) && offset && isThisChip()) setClock(offset);
}
