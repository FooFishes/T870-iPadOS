// SM-T870 的触摸屏驱动：从 NT36523 读出手指数据，作为内置触摸屏交给 iPadOS。
//
// 向系统发布两个 HID 设备，触摸屏和按键，由系统自带的 IOHIDEventDriver 解释（描述符见 TouchReport.h）。
// 系统没有给这类内置触摸屏的匹配项，这里补一条。边缘手势需要的标记见 EdgeMarker。
//
// 启动参数
//   gts7l-touch=1        读触摸芯片并发布
//   gts7l-touch=2        不接触硬件，只发布 HID 设备（QEMU 测试用）
//   gts7l-touch-demo=N   启动 N 秒后开始自动演示：上划、横划、点按，每 10 秒一个动作
//   gts7l-script=步骤/步骤/…   按时间表操作，每步 3 秒后截图（Gts7lDisplay/Screenshot.cpp）。没有人在平板旁边时用来测试
//       t秒               只截图
//       t秒:横.纵          点一下
//       t秒:横.纵.横.纵[.毫秒]   从一处划到另一处，默认 200 毫秒
//       t秒:u、t秒:m、t秒:=   从底部上滑（解锁、回主屏幕）；打开控制中心；再做一次上一个手指动作
//       t秒:p横.纵.横.纵[.毫秒]  用手写笔画一笔（Gts7lPen）
//       t秒:p横.纵          手写笔悬停在这里，按一下侧键
//       t秒:n1、t秒:n0      手写笔靠近并停住、离开；靠近时手指不起作用
//       t秒:n2             手指上滑到一半时手写笔靠近，这次滑动应当取消
//       t秒:c1、t秒:c0      合上、打开保护壳
//       t秒:k按键[.毫秒]   按一下实体按键：1 主屏幕，2 电源，4 音量上，8 音量下，12 两个一起按（旋转屏幕）。默认 100 毫秒，按住电源键 3000 毫秒出现关机滑块
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSUnserialize.h>
#include <pexpert/pexpert.h>
#include "HidDevices.h"
#include "I2cBus.h"
#include "OriginalHidDevice.h"
#include "TouchReport.h"

#define LOG(format, ...) IOLog("Gts7lTouch: " format "\n", ##__VA_ARGS__)

// 厂商和产品编号只用来让下面这条匹配项认出我们的设备
#define VENDOR 0x04E8
#define PRODUCT 0x0870
static const char personalities[] =
  "<array><dict>"
  "<key>CFBundleIdentifier</key><string>com.apple.iokit.IOHIDFamily</string>"
  "<key>IOClass</key><string>IOHIDEventDriver</string>"
  "<key>IOProviderClass</key><string>IOHIDInterface</string>"
  "<key>IOProbeScore</key><integer size=\"32\">60000</integer>"
  "<key>VendorID</key><integer size=\"32\">1256</integer>"
  "<key>ProductID</key><integer size=\"32\">2160</integer>"
  "</dict></array>";
static_assert(VENDOR == 1256 && PRODUCT == 2160, "personalities");

extern "C" void gts7l_screenshot(uint32_t number);   // Gts7lDisplay
extern "C" bool gts7l_display_blank(void);           // 同上，屏幕是否已熄灭
extern "C" void gts7l_pen_stroke(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t ms);   // Gts7lPen
extern "C" void gts7l_pen_button(uint32_t x, uint32_t y);
extern "C" void gts7l_pen_hover(bool on);
extern "C" void gts7l_cover(bool closed);
extern "C" void gts7l_motion_turn(void);             // Gts7lMotion，没有加速度计时转 90 度
extern "C" void gts7l_performance_touch(void);     // Gts7lPlatform，提前升频
extern "C" uintptr_t gts7l_event_driver_vtable[];   // IOHIDEventDriver 的虚函数表，由构建脚本绑定

// ---- 交给系统的设备 ----

class Gts7lHidPanel : public IOHIDDevice {
  OSDeclareDefaultStructors(Gts7lHidPanel)
public:
  using Kind = gts7l_hid_kind;
  static Gts7lHidPanel *publish(IOService *provider, const Kind &kind, OSDictionary *properties = nullptr);
  // 系统没有收下时隔一会儿再试两次：丢掉的如果是松开，系统会以为一直按着
  bool send(const uint8_t *data, size_t length) {
    memcpy(report->getBytesNoCopy(), data, length);
    for (int attempt = 0; attempt < 3; attempt++, IOSleep(2))
      if (handleReport(report, 0 /* 输入报告 */, 0) == kIOReturnSuccess) return true;
    undelivered++;
    if ((undelivered & (undelivered - 1)) == 0) LOG("%s: %llu reports not accepted", kind->name, undelivered);
    return false;
  }
  void free() override { OSSafeReleaseNULL(report); IOHIDDevice::free(); }
  OSString *newTransportString() const override { return OSString::withCString("I2C"); }
  OSString *newProductString() const override { return OSString::withCString(kind->name); }
  OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(VENDOR, 32); }
  OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(PRODUCT, 32); }
  IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override {
    *descriptor = IOBufferMemoryDescriptor::withBytes(kind->descriptor, *kind->descriptorSize, kIODirectionOut);
    return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
  }
private:
  const Kind *kind;
  IOBufferMemoryDescriptor *report;
  uint64_t undelivered;
};
OSDefineMetaClassAndStructors(Gts7lHidPanel, IOHIDDevice)

static void copyProperties(OSDictionary *from, IOService *to) {
  OSCollectionIterator *keys = from ? OSCollectionIterator::withCollection(from) : nullptr;
  while (OSObject *entry = keys ? keys->getNextObject() : nullptr)
    if (auto *key = OSDynamicCast(OSSymbol, entry)) to->setProperty(key, from->getObject(key));
  OSSafeReleaseNULL(keys);
}

Gts7lHidPanel *Gts7lHidPanel::publish(IOService *provider, const Kind &kind, OSDictionary *properties) {
  auto *panel = OSTypeAlloc(Gts7lHidPanel);
  if (!panel || !panel->init()) { OSSafeReleaseNULL(panel); return nullptr; }
  panel->kind = &kind;
  panel->report = IOBufferMemoryDescriptor::withCapacity(kind.reportSize, kIODirectionOut);
  panel->setProperty("Built-In", kOSBooleanTrue);
  copyProperties(properties, panel);
  if (panel->report && panel->attach(provider)) {
    if (panel->start(provider)) return panel;
    panel->detach(provider);
  }
  OSSafeReleaseNULL(panel);
  return nullptr;
}

// 这些 HID 设备的父节点，给它们一个独立的工作循环
class Gts7lTouchController : public IOService {
  OSDeclareDefaultStructors(Gts7lTouchController)
  IOWorkLoop *loop = nullptr;
public:
  bool start(IOService *provider) override {
    loop = IOWorkLoop::workLoop();
    return loop && IOService::start(provider);
  }
  void free() override { OSSafeReleaseNULL(loop); IOService::free(); }
  IOWorkLoop *getWorkLoop() const override { return loop; }
};
OSDefineMetaClassAndStructors(Gts7lTouchController, IOService)

// ---- 触摸 ----

namespace {
constexpr Gts7lHidPanel::Kind screenKind = {"Tab S7 Touch Screen", touch_descriptor, &touch_descriptor_size, TOUCH_REPORT_SIZE},
  buttonsKind = {"Tab S7 Buttons", button_descriptor, &button_descriptor_size, 1};
Gts7lHidPanel *screen, *buttons;
struct touch_tracker tracker;
struct palm_filter palms;
struct double_tap taps;
uint64_t reports, palmsIgnored;

// 只记录第 1、2、4、8…次，日志不会被刷屏
bool worthLogging(uint64_t count) { return (count & (count - 1)) == 0; }

uint64_t milliseconds() {
  uint64_t nanoseconds;
  absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
  return nanoseconds / 1000000;
}

// 系统靠触点事件里的 FromEdgeTip 标记识别从屏幕边缘划入的手势。苹果的触摸驱动会加上它，IOHIDEventDriver 不会。
// 这里替换那一个驱动对象的 dispatchEvent，发出事件之前给从边缘开始的触点补上标记。
// 类布局和虚函数的格号由 build-gts7l-touch.py 对照内核缓存核对
class EdgeMarker {
  enum : unsigned { eventGetType = 18, eventGetInteger = 23, eventSetInteger = 24, eventChildren = 0x18 };
  enum : uint32_t { typeDigitizer = 11, fieldIndex = 0xB0005, fieldMask = 0xB0007, fromEdgeTip = 0x800 };

  template <typename Function> static Function method(void *object, unsigned slot) {
    return reinterpret_cast<Function>((*static_cast<uintptr_t **>(object))[slot]);
  }
  static int integer(void *event, uint32_t field) { return method<int (*)(void *, uint32_t, IOOptionBits)>(event, eventGetInteger)(event, field, 0); }

  static void mark(void *event, unsigned edges) {
    if (method<uint32_t (*)(void *)>(event, eventGetType)(event) != typeDigitizer) return;
    int index = integer(event, fieldIndex);      // 报告里的触点编号，从 1 起
    if (index >= 1 && index <= NVT_CONTACTS && (edges >> (index - 1) & 1))
      method<void (*)(void *, uint32_t, int, IOOptionBits)>(event, eventSetInteger)(event, fieldMask, integer(event, fieldMask) | fromEdgeTip, 0);
  }

  // 与 deliver() 在同一个线程、同一次调用里执行
  static void dispatch(IOService *driver, void *event, IOOptionBits options) {
    unsigned edges = touch_edges(&tracker);
    auto *children = OSDynamicCast(OSArray, *reinterpret_cast<OSObject **>(static_cast<uint8_t *>(event) + eventChildren));
    for (unsigned i = 0; edges && children && i < children->getCount(); i++) mark(children->getObject(i), edges);
    if (edges && !logged && children) { logged = true; LOG("edge touch, %u fingers in the event, first mask %x", children->getCount(), children->getCount() ? integer(children->getObject(0), fieldMask) : 0); }
    hook.original(driver, event, options);
  }
  static bool logged;

public:
  static gts7l_event_hook hook;
};
bool EdgeMarker::logged;
gts7l_event_hook EdgeMarker::hook = {dispatch, nullptr, {}};

// 只换一个对象的虚函数表，别的 HID 设备不受影响
bool install(IOService *driver, gts7l_event_hook &hook) {
  enum : unsigned { dispatchEvent = 198 };
  auto &current = *reinterpret_cast<uintptr_t **>(driver);
  if (current != reinterpret_cast<uintptr_t *>(gts7l_event_driver_vtable)) return false;
  memcpy(hook.table, current - 2, sizeof(hook.table));
  hook.original = reinterpret_cast<gts7l_event_hook::Dispatch>(hook.table[2 + dispatchEvent]);
  hook.table[2 + dispatchEvent] = reinterpret_cast<uintptr_t>(hook.mine);
  barrier();
  current = hook.table + 2;
  return true;
}

// ---- 按键 ----
// 实体按键、双击唤醒和测试脚本在不同的线程里，都经过 press 合成一份状态再发送

struct button_mixer mixer;
bool mixing;

struct Mixing {
  Mixing() { while (__atomic_test_and_set(&mixing, __ATOMIC_ACQUIRE)) IOSleep(1); }
  ~Mixing() { __atomic_clear(&mixing, __ATOMIC_RELEASE); }
};

thread_call_t buttonsAgain;                // 系统没有收下时过一会儿再发

// 调用时持有 Mixing
void reportButtons() {
  uint8_t report;
  if (!buttons || !buttons_report(&mixer, &report)) return;
  if (buttons->send(&report, sizeof(report))) return buttons_delivered(&mixer, report);
  uint64_t deadline;
  clock_interval_to_deadline(buttons_refused(&mixer), kMillisecondScale, &deadline);
  thread_call_enter_delayed(buttonsAgain, deadline);
}
void reportAgain(thread_call_param_t, thread_call_param_t) { Mixing alone; reportButtons(); }

void press(enum button_source source, uint8_t pressed) {
  constexpr uint8_t both = BUTTON_VOLUME_UP | BUTTON_VOLUME_DOWN;
  Mixing alone;
  const uint8_t before = buttons_held(&mixer);
  mixer.held[source] = pressed;
  if ((buttons_held(&mixer) & both) == both && (before & both) != both) gts7l_motion_turn();
  reportButtons();
}

void releaseHome(thread_call_param_t, thread_call_param_t) { press(BUTTONS_DOUBLE_TAP, 0); }

// 本机扮演的 iPad 有主屏幕按钮，系统没有“轻点唤醒”。熄屏时双击，等于按一下主屏幕按钮。由定时器松开，这期间照常读触摸
void wakeOnDoubleTap(const struct nvt_contact *contacts, int count) {
  static thread_call_t release;
  if (!touch_double_tap(&taps, contacts, count, milliseconds()) || !gts7l_display_blank() || gts7l_cover_closed()) return;
  if (!release) release = thread_call_allocate(releaseHome, nullptr);
  LOG("double tap, %s", release ? "waking up" : "but no timer to release the button");
  if (!release) return;                    // 松不开的键不能按下
  uint64_t deadline;
  press(BUTTONS_DOUBLE_TAP, BUTTON_HOME);
  clock_interval_to_deadline(60, kMillisecondScale, &deadline);
  thread_call_enter_delayed(release, deadline);
}

// ---- 触点 ----

void deliver(const struct nvt_contact *contacts, int count) {
  if (count > 0) gts7l_performance_touch();
  uint8_t report[TOUCH_REPORT_SIZE];
  struct nvt_contact fingers[NVT_CONTACTS];
  const unsigned before = palms.rejected;
  count = palm_reject(&palms, contacts, count, gts7l_pen_near(), fingers);
  if ((palms.rejected & ~before) && (++palmsIgnored <= 20 || worthLogging(palmsIgnored))) LOG("touch ignored as a palm, %llu so far", palmsIgnored);
  if (touch_cancel(&tracker, palms.rejected, report)) screen->send(report, sizeof(report));
  if (!touch_encode(&tracker, fingers, count, report)) return;
  screen->send(report, sizeof(report));
  if (worthLogging(++reports)) LOG("report %llu: %d fingers", reports, count);   // 不记位置，屏幕键盘上的位置就是输入的内容
}

// 读不到可靠的数据，不知道手指还在不在。按取消报告，不会变成点按
void cancelTouches() {
  static uint64_t times;
  uint8_t report[TOUCH_REPORT_SIZE];
  const bool cancelled = touch_cancel(&tracker, ~0u, report);
  if (cancelled) screen->send(report, sizeof(report));
  if (touch_encode(&tracker, nullptr, 0, report)) screen->send(report, sizeof(report));
  taps = {};
  palm_lost(&palms);
  if (worthLogging(++times)) LOG("no usable data for %u ms, %llu times%s", TOUCH_LOST_AFTER, times, cancelled ? ", touches cancelled" : "");
}

void slide(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t ms, bool penArrives = false) {
  const int steps = static_cast<int>(max(ms / 12, 1u)), dx = static_cast<int>(x1 - x0), dy = static_cast<int>(y1 - y0);
  for (int i = 0; i <= steps; i++) {
    struct nvt_contact c = {0, 5, static_cast<uint16_t>(static_cast<int>(x0) + dx * i / steps), static_cast<uint16_t>(static_cast<int>(y0) + dy * i / steps)};
    if (penArrives && i == steps / 2) gts7l_pen_hover(true);
    deliver(&c, 1);
    wakeOnDoubleTap(&c, 1);
    IOSleep(12);
  }
  deliver(nullptr, 0);
  wakeOnDoubleTap(nullptr, 0);
}

void demonstrate() {
  static const struct { uint16_t x0, y0, x1, y1; } moves[] = {{800, 2552, 800, 900}, {1400, 1400, 200, 1400}, {800, 1400, 800, 1400}};
  static unsigned next;
  auto move = moves[next++ % 3];
  slide(move.x0, move.y0, move.x1, move.y1, 192);
}

}  // namespace

// 实体按键的状态，由 Gts7lPower 调用。按键设备还没有发布时先记着
extern "C" void gts7l_buttons(uint8_t pressed) { press(BUTTONS_KEYS, pressed); }

namespace {
// 参数 gts7l-script 的内容，边走边读
class Script {
  char text[640] = {};
  const char *at = text;
  uint32_t due = 0, shotDue = 0, shots = 0;
  uint32_t last[5] = {}, lastCount = 0;                    // 上一次手指的动作，“=” 再做一次
  bool number(uint32_t *value) {
    if (*at < '0' || *at > '9') return false;
    for (*value = 0; *at >= '0' && *at <= '9' && *value < 100000; at++) *value = *value * 10 + static_cast<uint32_t>(*at - '0');
    return true;
  }
  // 在竖屏的英文键盘上打字，G 是右侧的“前往”或换行，_ 是空格。遇到别的字符停止
  void type() {
    static const struct { const char *keys; uint16_t x, y, step; } rows[] = {{"1234567890-=", 164, 1960, 109}, {"qwertyuiop", 232, 2072, 109}, {"asdfghjkl", 252, 2200, 109}, {"G", 1500, 2200, 0}, {"zxcvbnm,.", 306, 2328, 109}, {"_", 824, 2456, 0}};
    for (;; at++) {
      uint32_t x = 0, y = 0;
      for (const auto &row : rows)
        for (uint32_t i = 0; row.keys[i]; i++) if (*at && row.keys[i] == *at) { x = row.x + i * row.step; y = row.y; }
      if (!x) return;
      slide(x, y, x, y, 48);
      IOSleep(80);
    }
  }
  void advance() {
    due = 0;
    if (*at == '/') at++;
    if (*at != 't' || (at++, !number(&due))) { if (*at) LOG("script stops at %s", at); due = 0; }
  }

public:
  void load() { if (PE_parse_boot_argn("gts7l-script", text, sizeof(text))) advance(); }
  void run(uint32_t now) {
    if (shotDue && now >= shotDue) { shotDue = 0; gts7l_screenshot(++shots); }
    if (!due || now < due || shotDue) return;
    uint32_t v[5] = {}, count = 0, key = 0, hold = 100;
    if (*at == ':' && at[1] == 'k') { at += 2; number(&key); if (*at == '.') { at++; number(&hold); } }
    if (*at == ':' && at[1] == 'w') { at += 2; LOG("script at %u s, screenshot %u: typing", now, shots + 1); type(); shotDue = now + 5; advance(); return; }
    if (*at == ':' && at[1] == 'c') { at += 2; if (number(&key)) gts7l_cover(key != 0); key = 0; }
    if (*at == ':' && at[1] == 'n') {
      at += 2;
      if (number(&key) && key == 2) { slide(800, 2550, 800, 1200, 400, true); gts7l_pen_hover(false); }
      else gts7l_pen_hover(key != 0);
      key = 0;
    }
    // 启动参数一共只有 1023 字节，常用的几个动作写成一个字母：u 从底部上滑（解锁、回主屏幕），m 打开控制中心，= 与上一次相同
    static const uint32_t up[] = {800, 2552, 800, 900}, menu[] = {1500, 5, 1500, 1300, 600};
    const char brief = *at == ':' ? at[1] : 0;
    if (brief == 'u' || brief == 'm' || brief == '=') {
      at += 2;
      const uint32_t *from = brief == 'u' ? up : brief == 'm' ? menu : last;
      count = brief == 'u' ? 4 : brief == 'm' ? 5 : lastCount;
      for (uint32_t i = 0; i < count; i++) v[i] = from[i];
    }
    const bool drawing = *at == ':' && at[1] == 'p';
    if (drawing) at++;
    if (drawing || *at == ':') do at++; while (count < 5 && number(&v[count]) && ++count && *at == '.');
    LOG("script at %u s, screenshot %u: key %u, %u numbers %u %u %u %u", now, shots + 1, key, count, v[0], v[1], v[2], v[3]);
    if (key) { press(BUTTONS_SCRIPT, static_cast<uint8_t>(key)); IOSleep(hold < 20000 ? hold : 20000); press(BUTTONS_SCRIPT, 0); }
    if (count && !drawing) { lastCount = count; for (uint32_t i = 0; i < 5; i++) last[i] = v[i]; }
    const bool inside = v[0] < TOUCH_WIDTH && v[2] < TOUCH_WIDTH && v[1] < TOUCH_HEIGHT && v[3] < TOUCH_HEIGHT;
    if (drawing && count >= 4 && inside) { gts7l_pen_stroke(v[0], v[1], v[2], v[3], count == 5 ? v[4] : 400); count = 0; }
    if (drawing && count == 2 && inside) { gts7l_pen_button(v[0], v[1]); count = 0; }
    if (count == 2 && inside) slide(v[0], v[1], v[0], v[1], 72);
    // 第三个数是连续点按的次数
    if (count == 3 && inside) for (uint32_t i = 0; i < v[2] && i < 5; i++) { slide(v[0], v[1], v[0], v[1], 72); IOSleep(100); }
    if (count >= 4 && inside) slide(v[0], v[1], v[2], v[3], count == 5 ? v[4] : 200);
    shotDue = now + 3;
    advance();
  }
};

class Nt36523 {
  // 设备树 i2c@994000：第 5 个引擎，引脚 12 和 13，芯片的中断输出接 15 号引脚
  I2cBus bus{{0x994000, 0x604, 0x5fc, 15, {12, 13}, 15}};
  struct nvt_info info = {};
  bool selected = false;                           // 芯片上选中的是手指数据那一页
  bool selectReports() {
    const uint8_t page[] = {0xFF, NVT_REPORT_PAGE >> 16, NVT_REPORT_PAGE >> 8 & 0xFF};
    return bus.transfer(NVT_ADDRESS, page, sizeof(page), nullptr, 0);
  }
  bool readAt(uint8_t offset, uint8_t *data, unsigned length) { return bus.transfer(NVT_ADDRESS, &offset, 1, data, length); }

public:
  bool start() {
    if (!bus.start()) return false;
    uint8_t state[2] = {}, data[NVT_INFO_SIZE];
    for (int attempt = 0; attempt < 60; attempt++) {
      bool answered = selectReports() && readAt(NVT_STATE_OFFSET, state, sizeof(state));
      if (attempt == 0 || attempt == 30) LOG("chip %s, state %02x, bus status %08x", answered ? "answers" : "does not answer", state[0], bus.lastError);
      if (answered && state[0] >= NVT_STATE_READY && state[0] <= 0xAF && readAt(NVT_INFO_OFFSET, data, sizeof(data)) && nvt_parse_info(data, &info)) {
        LOG("NT36523 firmware %02x, state %02x, %ux%u sensors, %ux%u", info.version, state[0], info.columns, info.rows, info.width, info.height);
        return info.width == TOUCH_WIDTH && info.height == TOUCH_HEIGHT;
      }
      if (attempt == 5) {
        const uint8_t reset[] = {0x00, 0x69};
        LOG("reset %s", bus.transfer(NVT_RESET_ADDRESS, reset, sizeof(reset), nullptr, 0) ? "sent" : "failed");
        IOSleep(35);
      }
      IOSleep(10);
    }
    return false;
  }

  bool interrupted() { return bus.takeInterrupt(); }

  // 读一次全部触点的快照，返回手指数量。读取失败或者数据不合理时返回 -1，下一次先重新选页：可能是芯片重启过，读到了别的页
  int read(struct nvt_contact contacts[NVT_CONTACTS]) {
    static uint64_t failures;
    uint8_t data[NVT_REPORT_SIZE];
    selected = selected || selectReports();
    const bool answered = selected && readAt(0, data, sizeof(data));
    const int count = answered ? nvt_parse_report(data, &info, contacts) : -1;
    if (count >= 0) return count;
    selected = false;
    if (worthLogging(++failures)) LOG("%s %llu times, bus status %08x", answered ? "unusable data" : "read failed", failures, bus.lastError);
    return -1;
  }
};

// 接管设备的驱动。匹配在别的线程里进行，还没有完成时返回空
IOService *driverOf(IOService *device) {
  OSIterator *children = device->getChildIterator(gIOServicePlane);
  IOService *driver = nullptr;
  while (OSObject *entry = children ? children->getNextObject() : nullptr)
    if (auto *interface = OSDynamicCast(IOService, entry)) driver = interface->getClient();
  OSSafeReleaseNULL(children);
  return driver;
}

// 这些设备共用的准备工作，只做一次
IOService *prepare() {
  OSReturn status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
  if (status != kOSReturnSuccess) { LOG("IOHIDFamily unavailable (%x)", status); return nullptr; }
  OSObject *object = OSUnserializeXML(personalities);
  OSArray *list = OSDynamicCast(OSArray, object);
  bool added = list && gIOCatalogue->addDrivers(list);
  OSSafeReleaseNULL(object);
  IOService *platform = IOService::getPlatform();
  auto *controller = OSTypeAlloc(Gts7lTouchController);
  if (!added || !controller || !controller->init() || !controller->attach(platform) || !controller->start(platform)) { LOG("cannot start"); return nullptr; }
  return controller;
}

IOService *hidController() {
  static bool busy, tried;
  static IOService *controller;
  while (__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE)) IOSleep(1);
  if (!tried) { tried = true; controller = prepare(); }
  __atomic_clear(&busy, __ATOMIC_RELEASE);
  return controller;
}

IOService *waitForDriver(IOService *device) {
  IOService *driver = nullptr;
  for (int i = 0; i < 500 && !(driver = driverOf(device)); i++) IOSleep(20);
  return driver;
}

// 按键不依赖触摸屏，在自己的线程里发布
bool publishing;
void publishButtons(void *, wait_result_t) {
  if (!buttonsAgain) buttonsAgain = thread_call_allocate(reportAgain, nullptr);
  IOService *controller = buttonsAgain ? hidController() : nullptr;
  Gts7lHidPanel *panel = controller ? Gts7lHidPanel::publish(controller, buttonsKind) : nullptr;
  IOService *driver = panel ? waitForDriver(panel) : nullptr;
  LOG("buttons %s", driver ? "published" : panel ? "published, but no driver took them" : "FAILED");
  if (!panel) return __atomic_clear(&publishing, __ATOMIC_RELEASE);
  Mixing alone;
  buttons = panel;
  reportButtons();                                 // 在这之前按住的
}

void run(void *parameter, wait_result_t) {
  static Nt36523 chip;
  static Script script;
  uint32_t demo = 0;
  bool hardware = parameter != nullptr;
  PE_parse_boot_argn("gts7l-touch-demo", &demo, sizeof(demo));
  if (hardware && !chip.start()) { LOG("touch screen unavailable"); hardware = false; if (!demo) return; }
  IOService *controller = hidController();
  screen = controller ? Gts7lHidPanel::publish(controller, screenKind) : nullptr;
  LOG("touch screen %s", screen ? "published" : "FAILED");
  if (!screen) return;

  // 等系统的驱动接管触摸屏
  IOService *driver = waitForDriver(screen);
  if (!driver) { LOG("no driver took the touch screen"); return; }
  LOG("driver %s%s, edge gestures %s", driver->getMetaClass()->getClassName(), driver->getProperty("DisplayIntegrated") == kOSBooleanTrue ? ", main screen" : "",
      install(driver, EdgeMarker::hook) ? "on" : "unavailable");

  int count = 0;                                   // 最后一次可靠的快照里有几根手指
  struct touch_recovery recovery = {};
  script.load();
  for (;;) {
    if (hardware && touch_should_read(&recovery, chip.interrupted(), count > 0, milliseconds())) {
      struct nvt_contact contacts[NVT_CONTACTS];
      const int now = chip.read(contacts);
      if (now >= 0) { count = now; deliver(contacts, count); wakeOnDoubleTap(contacts, count); }
      if (touch_after_read(&recovery, now >= 0, milliseconds())) { count = 0; cancelTouches(); }
    }
    IOSleep(count > 0 || recovery.pending ? 3 : 8);
    clock_sec_t seconds;
    clock_usec_t fraction;
    clock_get_system_microtime(&seconds, &fraction);
    if (demo && seconds >= demo) { demo = static_cast<uint32_t>(seconds) + 10; demonstrate(); }
    script.run(static_cast<uint32_t>(seconds));
  }
}
}  // namespace

extern "C" IOService *gts7l_hid_publish(const gts7l_hid_kind *kind, OSDictionary *properties, gts7l_event_hook *hook) {
  IOService *controller = hidController();
  Gts7lHidPanel *panel = controller ? Gts7lHidPanel::publish(controller, *kind, properties) : nullptr;
  IOService *driver = panel ? waitForDriver(panel) : nullptr;
  if (!driver) { LOG("%s: no driver took it", kind->name); return nullptr; }
  copyProperties(properties, driver);
  const bool hooked = hook && install(driver, *hook);
  LOG("%s: driver %s%s", kind->name, driver->getMetaClass()->getClassName(), !hook ? "" : hooked ? ", events extended" : ", events NOT extended");
  return panel;
}
extern "C" void gts7l_hid_send(IOService *device, const uint8_t *report, size_t length) { static_cast<Gts7lHidPanel *>(device)->send(report, length); }

// 发布按键设备，成功过就不再做。触摸驱动和按键驱动（Gts7lPower）谁先启动谁调用
extern "C" void gts7l_buttons_start(void) {
  thread_t thread;
  if (__atomic_test_and_set(&publishing, __ATOMIC_ACQ_REL)) return;
  if (kernel_thread_start(publishButtons, nullptr, &thread) == KERN_SUCCESS) return thread_deallocate(thread);
  LOG("no thread to publish the buttons");
  __atomic_clear(&publishing, __ATOMIC_RELEASE);
}

// 由 Gts7lPlatform 在 bsd_init 里调用
extern "C" void gts7l_touch_start(void) {
  uint32_t mode = 0;
  thread_t thread;
  if (!PE_parse_boot_argn("gts7l-touch", &mode, sizeof(mode)) || !mode) return;
  gts7l_buttons_start();
  if (kernel_thread_start(run, reinterpret_cast<void *>(static_cast<uintptr_t>(mode == 1)), &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
