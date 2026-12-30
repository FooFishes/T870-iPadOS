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
//   从 1 级依次做到指定的级。某一级失败就停下，并把自己打开的供电关掉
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
extern "C" uint32_t gts7l_display_changes(void); // 亮灭一共变了几次，奇数表示现在熄着
extern "C" void gts7l_display_wait(uint32_t seen, uint32_t milliseconds);   // 等到次数不再是 seen，或者时间到。0 表示一直等
extern "C" void gts7l_pen_stroke(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t ms);
extern "C" void gts7l_pen_button(uint32_t x, uint32_t y);
extern "C" void gts7l_pen_hover(bool on);
extern "C" void gts7l_cover(bool closed);

namespace {
constexpr uint32_t noHardware = 9;
constexpr gts7l_hid_kind penKind = {"Tab S7 Pen", pen_descriptor, &pen_descriptor_size, PEN_REPORT_SIZE},
  coverKind = {"Tab S7 Cover", cover_descriptor, &cover_descriptor_size, COVER_REPORT_SIZE};
IOService *pen, *cover;
volatile bool penNear, coverClosed;
uint64_t samples, changes, strokesLogged, visitsLogged;

bool worthLogging(uint64_t count) { return (count & (count - 1)) == 0; }
bool fewOrWorth(uint64_t count) { return count <= 40 || worthLogging(count); }   // 写字时每分钟有上百笔，不能都记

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
constexpr uint32_t inRange = 1u << 16, rangeChanged = 1u << 0;       // options 和 mask 里的位
// 手势事件的数据。Apple Pencil 用它报告轻点两下笔杆：手势 0，次数 2。应用默认切换到橡皮擦
struct GestureData { uint32_t size, type, options, depth, gesture, taps; };
constexpr uint32_t gestureType = 39;
// 选项的最高 8 位是阶段，4 表示结束。backboardd 丢弃阶段为 0 的手势（“filtering out generic event with zero phase”）；
// 用“开始”的话它会一直等结束，之后的手势都送给同一个程序
constexpr uint32_t phaseEnded = 4u << 24;
struct EventObject { void *table; uint64_t references; void *data; OSArray *children; uint64_t reserved[4]; uint64_t types; };
bool buttonWasDown;
struct pen_sample current;                         // 正在发送的状态，与 extend 在同一次调用里使用

// IOHIDEventDriver 丢掉倾角，把压力和高度换算成 0 到 1，还把有压力当作按下了第一个键。
// 系统要的是弧度、克和毫米，发出事件之前改好
void extend(IOService *driver, void *event, IOOptionBits options);
gts7l_event_hook hook = {extend, nullptr, {}};

// 笔的侧键当作轻点两下。这个事件已经发完，临时改成手势事件再发一次，然后恢复，系统照常释放它。
// 发送时系统只看数据里的大小和子事件，当场复制到各个队列
void tap(IOService *driver, EventObject *event, IOOptionBits options) {
  auto *gesture = static_cast<GestureData *>(event->data);
  const GestureData savedData = *gesture;
  OSArray *savedChildren = event->children;
  const uint64_t savedTypes = event->types;
  *gesture = {sizeof(GestureData), gestureType, phaseEnded, savedData.depth, 0, 2};
  event->children = nullptr;
  event->types = 1ull << gestureType;
  hook.original(driver, event, options);
  *gesture = savedData;
  event->children = savedChildren;
  event->types = savedTypes;
  LOG("side button sent as a double tap");
}

void extend(IOService *driver, void *event, IOOptionBits options) {
  auto field = [](void *object, unsigned offset) { return *reinterpret_cast<void **>(static_cast<uint8_t *>(object) + offset); };
  auto *children = OSDynamicCast(OSArray, static_cast<OSObject *>(field(event, 0x18)));
  auto *whole = static_cast<DigitizerData *>(field(event, 0x10));
  if (whole->size != digitizerSize || whole->type != digitizerType) { hook.original(driver, event, options); return; }
  // 见 deliver：笔离开时收到的是悬停事件，在这里改成“离开范围”
  auto leave = [](DigitizerData *data) { if (!current.near) { data->options &= ~inRange; data->mask |= rangeChanged; } };
  const uint32_t buttons = current.tip | current.button << 1 | current.eraser << 2;
  whole->buttons = buttons;
  leave(whole);
  const struct pen_direction direction = pen_direction(current.tilt_x, current.tilt_y);
  for (unsigned i = 0; children && i < children->getCount(); i++) {
    auto *data = static_cast<DigitizerData *>(field(children->getObject(i), 0x10));
    if (data->size != digitizerSize || data->type != digitizerType || data->transducer != stylus) continue;
    leave(data);
    data->buttons = buttons;
    data->pressure = pen_grams(current.pressure);
    data->z = pen_height(current.distance);
    data->orientation = polar;
    data->zenith = direction.zenith;
    data->azimuth = direction.azimuth;
    // 开头的落笔、抬笔、靠近、离开都记下，其余只记一部分
    if (worthLogging(++samples) || ((data->mask & 3) && fewOrWorth(++changes)))
      LOG("event %llu: %s, mask %x, buttons %x, %d g, tilt %lld/%lld mrad", samples, data->options & inRange ? "near" : "away", data->mask, data->buttons,
          data->pressure >> 16, (data->zenith * 1000LL) >> 16, (data->azimuth * 1000LL) >> 16);
  }
  hook.original(driver, event, options);
  const bool pressed = current.button && !buttonWasDown;
  buttonWasDown = current.button;
  if (pressed) tap(driver, static_cast<EventObject *>(event), options);
}

// 每一笔、每次从靠近到离开各写一行
void summarise(const struct pen_sample &sample) {
  static struct pen_summary s;
  auto pixels = [](int units) { return units / PEN_PIXEL; };
  auto degrees = [](int32_t radians) { return static_cast<int>(radians * 180LL / 205887); };
  pen_summarise(&s, &sample);
  if (s.points && !s.down) {
    const struct pen_direction most = pen_direction(s.tilt_x, s.tilt_y);
    if (fewOrWorth(++strokesLogged))
      LOG("stroke %llu: %u points, %d x %d pixels, up to %d g, tilt up to %d degrees towards %d", strokesLogged, s.points, pixels(s.right - s.left), pixels(s.bottom - s.top),
          pen_grams(s.pressure) >> 16, degrees(most.zenith), degrees(most.azimuth));
    s.points = 0;
  }
  if (sample.near || !(s.hovering + s.drawing)) return;
  if (fewOrWorth(++visitsLogged)) LOG("visit %llu: %u points above the screen, %u on it, %u strokes, side button %u times", visitsLogged, s.hovering, s.drawing, s.strokes, s.clicks);
  s = {};
}

void deliver(const struct pen_sample &sample) {
  static_assert(offsetof(EventObject, types) == 0x40 && offsetof(EventObject, children) == 0x18);
  uint8_t report[PEN_REPORT_SIZE];
  const bool leaving = penNear && !sample.near;
  penNear = sample.near;
  summarise(sample);
  if (!pen) return;
  const uint8_t height = current.distance;
  current = sample;
  if (leaving) {
    // 笔已经不接触屏幕时，IOHIDEventDriver 不发出“离开范围”的事件，悬停的光标会一直留着。
    // 先报告一次悬停，由 extend 改成离开；下面真正的离开只更新驱动自己记住的状态。
    // 与上一个完全相同的报告会被忽略，所以改动高度，extend 会写回正确的值
    struct pen_sample last = sample;
    last.near = true;
    last.distance = static_cast<uint8_t>(height ^ 1);
    pen_encode(&last, report);
    gts7l_hid_send(pen, report, sizeof(report));
  }
  pen_encode(&sample, report);
  gts7l_hid_send(pen, report, sizeof(report));
}

template <typename Value> void put(OSDictionary *to, const char *key, Value *value) { if (value) to->setObject(key, value); OSSafeReleaseNULL(value); }

bool publishPen() {
  if (pen) return true;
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
  uint64_t failures = 0, packets = 0, seen = 0;    // seen：上一次记日志时的 packets
  uint64_t answered = 0;                           // 芯片上一次应答的时间
  uint32_t failedInARow = 0, railAddress = 0;      // railAddress 不为 0 表示供电是这里打开的
  struct pen_power state = {};
  bool dark = false, wired = false;                // wired：总线已经打开，断电重来时不用再做一次

  // attempt 是第几次发这条命令，一直没有应答时只记一部分
  bool command(uint8_t value, uint32_t attempt) {
    const bool ok = bus.transfer(PEN_ADDRESS, &value, 1, nullptr, 0);
    if (!ok && worthLogging(attempt)) LOG("command %02x failed %u times, bus status %08x", value, attempt, bus.lastError);
    if (ok) answered = milliseconds();
    if (ok && attempt > 1) LOG("command %02x answered after %u attempts", value, attempt);
    IOSleep(50);
    return ok;
  }
  bool insist(uint8_t value) {
    for (uint32_t attempt = 1; attempt <= 5; attempt++) if (command(value, attempt)) return true;
    return false;
  }

  // 让芯片随屏幕工作和停下。熄屏时停下省电，也不会被笔碰亮；没有应答时下一次 poll 再试
  void follow() {
    if (gts7l_display_blank() != dark) {
      dark = !dark;
      if (dark) expire(~0ull);                     // 芯片停下以后不会再说笔离开了
    }
    const uint8_t value = pen_power_command(&state, !dark, milliseconds());
    if (!value) return;
    const bool ok = command(value, state.asked == !dark ? state.failures + 1 : 1);
    pen_power_answer(&state, !dark, ok, milliseconds());
    if (!ok) return;
    failedInARow = 0;
    if (dark) LOG("stopped while the screen is off, %llu packets since it was started", packets - seen);
    else LOG("started again");
    seen = packets;
  }

  void expire(uint64_t now) {
    if (!pen_expire(&tracker, now)) return;
    LOG("no data from the pen any more");
    deliver(tracker.now);
  }

  // ---- 供电 ----
  // 芯片用 ldoa13，电压在设备树里固定为 3300 毫伏。设备树里另一个使用者 st_fts 和它的总线都是关闭的。
  // 这一路从 1504 毫伏开始，每级 8 毫伏（Linux 的 qcom-rpmh-regulator.c），3300 不在级上，硬件可能进到 3304，所以用低一级的 3296
  static constexpr uint32_t railLimit = 3300, railLevel = 3296, railMode = 7;   // 7 是大电流模式
  static_assert((railLevel - 1504) % 8 == 0 && railLevel <= railLimit);
  struct Rail { bool known; uint32_t address, millivolts; bool on; };

  // 没有被请求过的供电读到的是预设的电压；请求之后最高位为 1（见 Gts7lPcie 的日志）
  Rail look(const char *name, const char *when) {
    struct command_entry entry;
    if (!rpmh.find(name, &entry)) { LOG("supply %s is not in the command database", name); return {}; }
    uint32_t level = 0, on = 0, mode = 0;
    const bool ok = rpmh.read(entry.address, &level) && rpmh.read(entry.address + 4, &on) && rpmh.read(entry.address + 8, &mode);
    LOG("supply %s at %05x %s: %s, %u mV, %s, mode %u, raw %08x %08x", name, entry.address, when, ok ? "read" : "NO ANSWER", level & 0xffff, on & 1 ? "on" : "off", mode & 0xff,
        level, on);
    return {ok, entry.address, level & 0xffff, (on & 1) != 0};
  }

  // 先设电压，确认没有超过上限再打开；打开后再确认一次，超过就关掉
  bool turnOn() {
    const Rail before = look("ldoa13", "before");
    if (!before.known) return false;
    const RpmhCommand level[] = {{before.address, railLevel}, {before.address + 8, railMode}}, on = {before.address + 4, 1};
    if (!rpmh.write(level, 2)) { LOG("the voltage was not confirmed, not switching on"); return false; }
    const Rail set = look("ldoa13", "with the voltage set");
    if (!set.known || set.millivolts > railLimit) { LOG("not switching on"); return false; }
    if (!before.on) railAddress = before.address;
    const bool confirmed = rpmh.write(&on, 1);
    const Rail now = look("ldoa13", "switched on");
    if (confirmed && now.known && now.on && now.millivolts <= railLimit) return true;
    LOG("supply is wrong");
    return false;
  }

public:
  void inspect() {
    logPin(flashPin);
    logPin(storedPin);
    logPin(interruptPin);
    if (!rpmh.start()) { LOG("cannot reach the supply hardware"); return; }
    look("ldoa13", "now");
    look("bobc1", "now");                          // ldoa13 的输入。只读，它也给别的器件供电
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
    if (!turnOn()) return false;
    IOSleep(200);                                  // 芯片启动的时间，与三星的驱动相同
    // 芯片有电之后引脚可能改变
    logPin(storedPin);
    logPin(interruptPin);
    return true;
  }

  bool identify() {
    if (!wired && !(wired = bus.start())) { LOG("bus unavailable"); return false; }
    for (int attempt = 0; attempt < 10; attempt++) {
      uint8_t data[PEN_QUERY_SIZE] = {};
      struct pen_info info;
      const bool answered = bus.receive(PEN_ADDRESS, data, sizeof(data));
      if (answered && pen_parse_info(data, &info)) {
        LOG("chip %02x, firmware %04x, %ux%u, pressure %u, tilt %u/%u, height %u", info.chip, info.firmware, info.x, info.y, info.pressure, info.tilt_x, info.tilt_y,
            info.distance);
        tracker.range = {info.x, info.y};
        if (pen_usable(&info)) return true;
        LOG("these ranges do not fit the screen, not using it");
        return false;
      }
      if (attempt == 0 || attempt == 9)
        LOG("query %d: %s, bus status %08x, %02x %02x %02x %02x | %02x %02x %02x %02x", attempt, answered ? "not a chip description" : "no answer", bus.lastError, data[0], data[1],
            data[2], data[3], data[16], data[17], data[18], data[19]);
      IOSleep(50);
    }
    return false;
  }

  bool begin() {
    if (!interrupt.base && !open(interruptPin, &interrupt)) return false;
    interrupt.write(0, 0);                         // 普通输入，不用内部电阻
    LOG("interrupt level %u", high(interrupt));
    if (!insist(PEN_COMMAND_LEAVE_SURVEY) || !insist(PEN_COMMAND_STOP) || !insist(PEN_COMMAND_START)) return false;
    pen_power_answer(&state, true, true, milliseconds());
    failedInARow = 0;
    dark = false;                                  // 屏幕如果又熄灭了，下一次 poll 会让它停下
    return true;
  }

  // 走到 level 为止，返回失败的那一步，成功时返回空
  const char *start(uint32_t level) {
    if (!power()) return "level 2, supply";
    if (level >= 3 && !identify()) return "level 3, reading the chip";
    return level >= 4 && !begin() ? "level 4, starting the chip" : nullptr;
  }

  // 芯片已经不能用：该停下或者开始时一直不应答，或者有数据却连续约一秒读不出来
  bool deaf() const { return !state.sure && state.failures >= PEN_DEAF; }
  bool broken() const { return deaf() || failedInARow >= 50; }
  uint64_t lastAnswer() const { return answered; }

  void stop(const char *where) {
    expire(~0ull);                                 // 不让光标和手掌过滤一直留着
    if (!railAddress) { LOG("stopped: %s", where); return; }
    const RpmhCommand off = {railAddress + 4, 0};
    const bool done = rpmh.write(&off, 1);
    LOG("stopped: %s, switching the supply off: %s", where, done ? "done" : "NOT confirmed");
    look("ldoa13", "afterwards");
    if (done) railAddress = 0;                     // 没有确认时仍由这里负责，下一次停下时再关
  }

  // 有数据时芯片把中断引脚拉低，读走一个包就松开。返回多少毫秒之后再来看
  unsigned poll() {
    uint8_t data[PEN_PACKET_SIZE];
    follow();
    if (high(interrupt)) {
      expire(milliseconds());
      return dark || !state.sure ? 50 : penNear ? 1 : 8;
    }
    if (!bus.receive(PEN_ADDRESS, data, sizeof(data))) {
      // 停着的芯片不回答不算坏
      if (state.sure && state.running) failedInARow++;
      if (worthLogging(++failures)) LOG("read failed %llu times, bus status %08x", failures, bus.lastError);
      expire(milliseconds());
      return dark || !state.sure ? 50 : 20;
    }
    failedInARow = 0;
    answered = milliseconds();
    if (worthLogging(++packets)) LOG("packet %llu: kind %u, state %x", packets, data[0] & 15, data[0] >> 4);   // 不记位置
    // 停下的命令还没有应答时可能仍有数据，读走，但不交给系统
    if (!dark && pen_update(&tracker, data, milliseconds())) deliver(tracker.now);
    else expire(milliseconds());                   // 只来别的包、没有坐标时也一样
    return 1;
  }
};

// 完整地启动一次。芯片能用以后才让系统看到手写笔；系统收不下时芯片也不必开着
const char *startAll(Wacom &chip) {
  const char *failed = chip.start(4);
  return failed ? failed : publishPen() ? nullptr : "level 4, publishing the pen";
}

// 供电已经关掉。以后每次亮屏重新识别一次，开机时还有几次补探，返回它是否又能用了；试够了次数就返回 false，到重启为止不再用它
bool revive(Wacom &chip, struct pen_rescue *rescue) {
  const uint64_t off = milliseconds();
  while (!pen_rescue_over(rescue)) {
    for (uint32_t changes; !pen_rescue_due(rescue, changes = gts7l_display_changes(), milliseconds());)
      gts7l_display_wait(changes, pen_rescue_wait(rescue, changes, milliseconds()));
    const uint64_t woken = milliseconds();
    const char *failed = startAll(chip);
    LOG("screen is on, try %u of %u, %u extra tries left: the chip %s, it took %llu ms, off for %llu s", rescue->tries, PEN_RESCUES, rescue->probes,
        failed ? "is still NOT usable" : "is usable", milliseconds() - woken, (woken - off) / 1000);
    if (!failed) return true;
    chip.stop(failed);
  }
  LOG("not trying again before the next restart");
  return false;
}

void runPen(void *parameter, wait_result_t) {
  static Wacom chip;
  const auto level = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(parameter));
  if (level == noHardware) { publishPen(); return; }
  if (!isThisChip()) { LOG("not this tablet"); return; }
  chip.inspect();
  if (level < 2) return;
  struct pen_rescue rescue = {};
  if (const char *failed = level < 4 ? chip.start(level) : startAll(chip)) {
    chip.stop(failed);
    if (level < 4) return;                         // 自检做到哪一步就停在哪一步
    pen_rescue_lost(&rescue, gts7l_display_changes(), false, 0);
    pen_rescue_boot(&rescue, milliseconds());
    if (!revive(chip, &rescue)) return;
  }
  LOG("level %u reached", level > 4 ? 4 : level);
  if (level < 4) return;
  do {
    const uint64_t began = milliseconds();
    while (!chip.broken()) IOSleep(chip.poll());
    // 亮屏的命令没有应答时，这次亮屏还没有重新识别过，不用等下一次
    const bool atOnce = chip.deaf();
    chip.stop(atOnce ? "the chip does not answer commands any more" : "the chip does not answer any more");
    pen_rescue_lost(&rescue, gts7l_display_changes(), atOnce, max(chip.lastAnswer(), began) - began);
  } while (revive(chip, &rescue));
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
extern "C" bool gts7l_cover_closed(void) { return coverClosed; }

// 自动演示，坐标的单位是像素：在同一点悬停并按一下侧键，或者画一笔
extern "C" void gts7l_pen_button(uint32_t x, uint32_t y) {
  struct pen_sample sample = {};
  sample.x = static_cast<uint16_t>(x * PEN_PIXEL);
  sample.y = static_cast<uint16_t>(y * PEN_PIXEL);
  sample.distance = 40;
  for (int i = 0; i < 40; i++) {
    sample.near = i < 39;
    sample.button = i >= 15 && i < 25;
    deliver(sample);
    IOSleep(8);
  }
}

extern "C" void gts7l_pen_stroke(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t ms) {
  auto scaled = [](uint32_t pixel) { return static_cast<uint16_t>(pixel * PEN_PIXEL); };
  const uint16_t from[] = {scaled(x0), scaled(y0)}, to[] = {scaled(x1), scaled(y1)};
  const int steps = static_cast<int>(max(ms / 8, 2u));
  struct pen_sample sample;
  for (int i = 0; pen_stroke(&sample, i, steps, from, to); i++) { deliver(sample); IOSleep(8); }
}

// 停在屏幕中央上方，或者离开。用来检查手掌的触摸是否被忽略
extern "C" void gts7l_pen_hover(bool on) {
  struct pen_sample sample = {};
  sample.near = on;
  sample.x = PEN_WIDTH / 2;
  sample.y = PEN_HEIGHT / 2;
  sample.distance = 40;
  deliver(sample);
}

extern "C" void gts7l_cover(bool closed) {
  const uint8_t report = closed;
  coverClosed = closed;
  LOG("cover %s", closed ? "closed" : "opened");
  if (cover) gts7l_hid_send(cover, &report, sizeof(report));
}

// 由 Gts7lPlatform 在 bsd_init 里调用
extern "C" void gts7l_pen_start(void) {
  begin("gts7l-pen", runPen);
  begin("gts7l-cover", runCover);
}
