// SM-T870 的手写笔（WACOM W9021，I2C 地址 0x56）和保护壳的磁铁传感器。
//
// 手写笔作为内置的 Stylus 交给 iPadOS，应用收到的触摸类型和 Apple Pencil 相同。笔在屏幕附近时，手指的触摸
// 当作手掌（Gts7lTouch）。保护壳的状态作为苹果的霍尔传感器交给系统，合上时熄屏，打开时亮屏。
//
// 启动参数 gts7l-pen，数字越大走得越远：
//   0 或没有   不接触硬件
//   1          读供电、引脚的状态，什么都不改
//   2          另外给芯片供电，并让它离开烧写模式
//   3          另外打开 I2C 总线，读芯片的型号和坐标范围
//   4          另外让芯片开始工作，把手写笔交给系统
//   9          不接触硬件，只向系统登记手写笔，供模拟器和 gts7l-script 使用
// 启动参数 gts7l-cover：
//   1          只记录磁铁传感器的变化
//   2          另外交给系统
//   9          不接触硬件，只向系统登记传感器
//
// 芯片的固件只读不写：烧写用的地址 0x09 和引脚的高电平都不使用。
// 供电、引脚的编号来自本机设备树的 wacom@56、hall 和 hall_wacom，引脚分区来自 Linux 的 pinctrl-sm8250.c。
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "../Gts7lPcie/Rpmh.h"
#include "../Gts7lTouch/HidDevices.h"
#include "../Gts7lTouch/I2cBus.h"
#include "PenLogic.h"

#define LOG(format, ...) IOLog("Gts7lPen: " format "\n", ##__VA_ARGS__)

extern "C" bool gts7l_display_blank(void);        // Gts7lDisplay，屏幕是否已熄灭
extern "C" void gts7l_pen_stroke(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t ms);
extern "C" void gts7l_cover(bool closed);

namespace {
constexpr uint32_t noHardware = 9;
constexpr gts7l_hid_kind penKind = {"Tab S7 Pen", pen_descriptor, &pen_descriptor_size, PEN_REPORT_SIZE},
  coverKind = {"Tab S7 Cover", cover_descriptor, &cover_descriptor_size, COVER_REPORT_SIZE};
IOService *pen, *cover;
volatile bool penNear;
uint64_t samples;

bool worthLogging(uint64_t count) { return (count & (count - 1)) == 0; }

uint64_t milliseconds() {
  uint64_t now;
  absolutetime_to_nanoseconds(mach_absolute_time(), &now);
  return now / NSEC_PER_MSEC;
}

// ---- 交给系统 ----

// IOHIDEvent 里数字化仪事件的数据。布局由 build-gts7l-pen.py 对照内核缓存核对
struct DigitizerData {
  uint32_t size, type, options, depth;
  int32_t x, y, z;
  uint32_t index, transducer, identity, mask, childMask, buttons;
  int32_t pressure, sidePressure, twist;
  uint32_t orientation;                            // 1 表示后面两项是倾角和方位角
  int32_t zenith, azimuth;
};
constexpr uint32_t digitizerSize = 0x68, digitizerType = 11, stylus = 0, polar = 1;
struct pen_sample current;                         // 正在发送的状态，与 extend 在同一次调用里使用

// IOHIDEventDriver 丢掉倾角，把压力和高度换算成 0 到 1。系统要的是弧度、克和毫米，发出事件之前改好
void extend(IOService *driver, void *event, IOOptionBits options);
gts7l_event_hook hook = {extend, nullptr, {}};

void extend(IOService *driver, void *event, IOOptionBits options) {
  auto field = [](void *object, unsigned offset) { return *reinterpret_cast<void **>(static_cast<uint8_t *>(object) + offset); };
  auto *children = OSDynamicCast(OSArray, static_cast<OSObject *>(field(event, 0x18)));
  const struct pen_direction direction = pen_direction(current.tilt_x, current.tilt_y);
  for (unsigned i = 0; children && i < children->getCount(); i++) {
    auto *data = static_cast<DigitizerData *>(field(children->getObject(i), 0x10));
    if (data->size != digitizerSize || data->type != digitizerType || data->transducer != stylus) continue;
    data->pressure = pen_grams(current.pressure);
    data->z = pen_height(current.distance);
    data->orientation = polar;
    data->zenith = direction.zenith;
    data->azimuth = direction.azimuth;
    if (worthLogging(++samples)) LOG("event %llu: mask %x, buttons %x, index %u, %d g, tilt %lld/%lld mrad", samples, data->mask, data->buttons, data->index,
                                     data->pressure >> 16, (data->zenith * 1000LL) >> 16, (data->azimuth * 1000LL) >> 16);
  }
  hook.original(driver, event, options);
}

void deliver(const struct pen_sample &sample) {
  uint8_t report[PEN_REPORT_SIZE];
  if (sample.near != penNear) LOG("pen %s", sample.near ? "near" : "gone");
  penNear = sample.near;
  if (!pen) return;
  current = sample;
  pen_encode(&sample, report);
  gts7l_hid_send(pen, report, sizeof(report));
}

template <typename Value> void put(OSDictionary *to, const char *key, Value *value) { if (value) to->setObject(key, value); OSSafeReleaseNULL(value); }

bool publishPen() {
  OSDictionary *properties = OSDictionary::withCapacity(2);
  if (!properties) return false;
  // backboardd 用这两项换算压力和悬停高度
  put(properties, "AccurateMaxDigitizerPressureValue", OSNumber::withNumber(PEN_GRAMS, 32));
  put(properties, "MaxHoverHeight", OSNumber::withNumber(PEN_HOVER, 32));
  pen = gts7l_hid_publish(&penKind, properties, &hook);
  OSSafeReleaseNULL(properties);
  return pen != nullptr;
}

bool publishCover() {
  // IOHIDEventDriver 只接受这张表里列出的厂商用法
  OSDictionary *pair = OSDictionary::withCapacity(2), *properties = OSDictionary::withCapacity(1);
  OSArray *pairs = OSArray::withCapacity(1);
  if (pair && properties && pairs) {
    put(pair, "BlessedUsagePage", OSNumber::withNumber(0xFF09, 32));
    put(pair, "BlessedUsage", OSNumber::withNumber(1, 32));
    pairs->setObject(pair);
    properties->setObject("BlessedUsagePairs", pairs);
    cover = gts7l_hid_publish(&coverKind, properties, nullptr);
  }
  OSSafeReleaseNULL(pair);
  OSSafeReleaseNULL(pairs);
  OSSafeReleaseNULL(properties);
  return cover != nullptr;
}

// ---- 硬件 ----

// 引脚控制器里每个引脚一页
constexpr uint64_t west = 0xf100000, north = 0xf900000;
struct Pin { const char *name; uint64_t bank; unsigned number; };
constexpr Pin flashPin = {"flash mode", north, 6}, storedPin = {"pen stored", north, 7}, interruptPin = {"interrupt", west, 136},
              coverPin = {"cover", west, 157}, penCoverPin = {"pen cover", north, 110};
enum : uint32_t { outputEnabled = 1u << 9 };

bool open(const Pin &pin, Registers *page) { return page->adopt(mapPhysical(pin.bank + 0x1000 * pin.number, 0x1000, 0)); }
bool high(const Registers &page) { return page.read(4) & 1; }

void logPin(const Pin &pin) {
  Registers page;
  if (open(pin, &page)) LOG("pin %u (%s): %03x, level %u", pin.number, pin.name, page.read(0), high(page));
  page.release();
}

class Wacom {
  I2cBus bus{{0x88c000, 0x3a4, 0x39c, 7, {52, 53}, -1, 2}};
  Rpmh rpmh;
  Registers interrupt;
  struct pen_tracker tracker = {};
  uint64_t failures = 0, packets = 0;
  bool running = false;

  bool command(uint8_t value) {
    const bool ok = bus.transfer(PEN_ADDRESS, &value, 1, nullptr, 0);
    if (!ok) LOG("command %02x failed, bus status %08x", value, bus.lastError);
    IOSleep(50);
    return ok;
  }

  // 只有手写笔用这一路。设备树写明固定 3.3 伏、大电流模式
  bool supply(bool turnOn) {
    struct command_entry rail;
    if (!rpmh.start() || !rpmh.find("ldoa13", &rail)) { LOG("supply ldoa13 is not in the command database"); return false; }
    auto show = [&](const char *when) {
      uint32_t level = 0, on = 0, mode = 0;
      const bool ok = rpmh.read(rail.address, &level) && rpmh.read(rail.address + 4, &on) && rpmh.read(rail.address + 8, &mode);
      LOG("supply ldoa13 at %05x %s: %s, %u mV, on %x, mode %x", rail.address, when, ok ? "read" : "no answer", level, on, mode);
    };
    show("now");
    if (!turnOn) return true;
    const RpmhCommand commands[] = {{rail.address, 3300}, {rail.address + 8, 7}, {rail.address + 4, 1}};
    const bool ok = rpmh.write(commands, 3);
    show(ok ? "after the vote" : "after a vote that was NOT confirmed");
    return ok;
  }

public:
  void inspect() {
    logPin(flashPin);
    logPin(storedPin);
    logPin(interruptPin);
    supply(false);
  }

  bool power() {
    Registers flash;
    if (!open(flashPin, &flash)) return false;
    // 上电时这个引脚为高，芯片会进入烧写模式
    const bool wasHigh = high(flash);
    flash.write(4, 0);
    flash.write(0, outputEnabled);
    LOG("flash mode pin was %s, now %u", wasHigh ? "HIGH, the chip may be in flash mode" : "low", high(flash));
    flash.release();
    if (!supply(true)) return false;
    IOSleep(200);
    return true;
  }

  bool identify() {
    if (!bus.start()) { LOG("bus unavailable"); return false; }
    for (int attempt = 0; attempt < 10; attempt++) {
      uint8_t data[PEN_QUERY_SIZE] = {};
      struct pen_info info;
      const bool answered = bus.receive(PEN_ADDRESS, data, sizeof(data));
      if (answered && pen_parse_info(data, &info)) {
        LOG("chip %02x, firmware %04x, %ux%u, pressure %u, tilt %u/%u, height %u", info.chip, info.firmware, info.x, info.y, info.pressure, info.tilt_x, info.tilt_y,
            info.distance);
        const bool known = info.x == PEN_SENSOR_X && info.y == PEN_SENSOR_Y && info.pressure == PEN_PRESSURE;
        if (!known) LOG("unexpected ranges, not using it");
        return known;
      }
      if (attempt == 0 || attempt == 9)
        LOG("query %d: %s, bus status %08x, %02x %02x %02x %02x | %02x %02x %02x %02x", attempt, answered ? "not a chip description" : "no answer", bus.lastError, data[0], data[1],
            data[2], data[3], data[16], data[17], data[18], data[19]);
      IOSleep(50);
    }
    return false;
  }

  bool begin() {
    if (!open(interruptPin, &interrupt)) return false;
    interrupt.write(0, 0);                         // 普通输入，不用内部电阻
    LOG("interrupt level %u", high(interrupt));
    running = command(PEN_COMMAND_LEAVE_SURVEY) && command(PEN_COMMAND_STOP) && command(PEN_COMMAND_START);
    return running;
  }

  // 有数据时芯片把中断引脚拉低，读走一个包就松开
  void poll() {
    uint8_t data[PEN_PACKET_SIZE];
    // 熄屏时让芯片停下，省电，也不会被笔碰亮
    if (gts7l_display_blank() == running) {
      running = !running;
      command(running ? PEN_COMMAND_START : PEN_COMMAND_STOP);
      LOG("%s", running ? "started again" : "stopped while the screen is off");
    }
    if (high(interrupt)) {
      if (pen_expire(&tracker, milliseconds())) { LOG("no data from the pen any more"); deliver(tracker.now); }
      return;
    }
    if (!bus.receive(PEN_ADDRESS, data, sizeof(data))) {
      if (worthLogging(++failures)) LOG("read failed %llu times, bus status %08x", failures, bus.lastError);
      return;
    }
    if (worthLogging(++packets)) LOG("packet %llu: kind %u, state %x", packets, data[0] & 15, data[0] >> 4);   // 不记位置
    if (pen_update(&tracker, data, milliseconds())) deliver(tracker.now);
  }
};

void runPen(void *parameter, wait_result_t) {
  static Wacom chip;
  const auto level = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(parameter));
  if (level == noHardware) { publishPen(); return; }
  if (!isThisChip()) { LOG("not this tablet"); return; }
  chip.inspect();
  if (level < 2 || !chip.power() || level < 3 || !chip.identify() || level < 4) return;
  if (!publishPen() || !chip.begin()) return;
  for (;;) { chip.poll(); IOSleep(penNear ? 1 : 8); }
}

void runCover(void *parameter, wait_result_t) {
  static struct cover_tracker tracker;
  const auto level = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(parameter));
  const bool hardware = level != noHardware;
  if (hardware && !isThisChip()) { LOG("not this tablet"); return; }
  if (level >= 2) publishCover();
  if (!hardware) return;
  Registers hall, penHall;
  if (!open(coverPin, &hall) || !open(penCoverPin, &penHall)) return;
  logPin(coverPin);
  logPin(penCoverPin);
  bool other = high(penHall);
  for (;; IOSleep(20)) {
    if (high(penHall) != other) { other = !other; LOG("pen cover sensor %u", other); }
    if (cover_update(&tracker, !high(hall), milliseconds())) gts7l_cover(tracker.closed);
  }
}

void begin(const char *argument, thread_continue_t body) {
  uint32_t level = 0;
  thread_t thread;
  if (!PE_parse_boot_argn(argument, &level, sizeof(level)) || !level) return;
  if (kernel_thread_start(body, reinterpret_cast<void *>(static_cast<uintptr_t>(level)), &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
}  // namespace

extern "C" bool gts7l_pen_near(void) { return penNear; }

// 自动演示的一笔，坐标的单位是像素
extern "C" void gts7l_pen_stroke(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t ms) {
  auto scaled = [](uint32_t pixel) { return static_cast<uint16_t>(pixel * PEN_WIDTH / 1600); };
  const uint16_t from[] = {scaled(x0), scaled(y0)}, to[] = {scaled(x1), scaled(y1)};
  const int steps = static_cast<int>(max(ms / 8, 2u));
  struct pen_sample sample;
  for (int i = 0; pen_stroke(&sample, i, steps, from, to); i++) { deliver(sample); IOSleep(8); }
}

extern "C" void gts7l_cover(bool closed) {
  const uint8_t report = closed;
  LOG("cover %s", closed ? "closed" : "opened");
  if (cover) gts7l_hid_send(cover, &report, sizeof(report));
}

// 由 Gts7lPlatform 在 bsd_init 里调用
extern "C" void gts7l_pen_start(void) {
  begin("gts7l-pen", runPen);
  begin("gts7l-cover", runCover);
}
