// 寄存器位置和顺序来自 Linux 的 camcc-sm8250.c、gcc-sm8250.c、gdsc.c、clk-alpha-pll.c（v6.12），引脚来自平板的设备树。
//
// 只用一个 PLL（1200 MHz，另外给出 600 和 400 MHz）。接收端选 IFE-lite：它只需要相机的总供电，不需要 IFE 自己的供电开关和另外的 PLL
#include "CameraPower.h"
#include "CameraLogic.h"
#include "../Gts7lPcie/Rpmh.h"

namespace {
constexpr uint64_t mainClocks = 0x100000, cameraClocks = 0xad00000;
enum MainClock : unsigned { mainAhb = 0xb008, mainAxi = 0xb02c, mainSlowAxi = 0xb030, mainCrystal = 0xb040 };
// 每个时钟源有两个寄存器：+0 命令，+4 来源和分频
enum ClockSource : unsigned { slowBusSource = 0x7058, dataBusSource = 0xc0f8, cci0Source = 0xc0bc, cci1Source = 0xc0d8, receiverSource = 0xa068,
                              liteSource = 0xc000, liteDecoderSource = 0xc01c, mclkSource = 0x5000, phyTimerSource = 0x6000 };
enum ClockSwitch : unsigned { powerSwitchClock = 0xc16c, controlBus = 0xc0f4, coreBus = 0xc150, dataBus = 0xc114, dataBusCrystal = 0xc11c,
                              cci0Clock = 0xc0d4, cci1Clock = 0xc0f0, liteBus = 0xc040, liteData = 0xc044, liteClock = 0xc018, liteReceiver = 0xc03c,
                              liteDecoder = 0xc034, mclkClock = 0x5018, phyTimerClock = 0x6018, phyClock = 0x601c };
constexpr unsigned mclkStride = 0x1c, phyStride = 0x20;
constexpr unsigned powerSwitch = 0xc144;
enum PllRegister : unsigned { pllMode = 0x00, pllL = 0x04, pllCalibration = 0x08, pllUser = 0x0c, pllConfig = 0x18, pllStatus = 0x30, pllOperation = 0x38, pllFraction = 0x40 };
enum Parent : unsigned { crystal = 0, pllHalf = 2, pllThird = 3 };           // 19.2、600、400 MHz
constexpr uint32_t clockOff = 1u << 31, pllLocked = 1u << 31, pllOutput = 1u << 0, pllNotReset = 1u << 2, pllBypassLatch = 1u << 23, pllCalibrated = 1u << 27;

Registers main, camera;
Rpmh rpmh;
bool opened, memoryReady;

bool map() {
  return (main.base || main.adopt(mapPhysical(mainClocks, 0x10000, 0))) && (camera.base || camera.adopt(mapPhysical(cameraClocks, 0x10000, 0)));
}

template <typename Test> bool until(Test test, unsigned microseconds) {
  for (unsigned i = 0; i < microseconds / 10; i++) { if (test()) return true; IODelay(10); }
  return test();
}

bool enable(const Registers &r, unsigned offset, const char *name, bool on = true) {
  r.write(offset, on ? r.read(offset) | 1 : r.read(offset) & ~1u);
  if (!on) return true;
  // 第 1 位表示由硬件自动开关，空闲时显示为关闭是正常的
  const bool ok = until([&] { const uint32_t v = r.read(offset); return !(v & clockOff) || (v & 2); }, 500);
  if (!ok) LOG("clock %s does not run: %08x", name, r.read(offset));
  return ok;
}

// Linux 和安卓都把 cam_cc_core_ahb 标成 BRANCH_HALT_DELAY：它不报告自己有没有在转，只能等一会儿
bool enableUnseen(const Registers &r, unsigned offset) {
  r.write(offset, r.read(offset) | 1);
  IODelay(10);
  return true;
}

bool select(unsigned source, Parent parent, unsigned halfDivider, const char *name) {
  camera.write(source + 4, source_config(parent, halfDivider));
  camera.write(source, camera.read(source) | 1);
  const bool ok = until([&] { return !(camera.read(source) & 1); }, 500);
  if (!ok) LOG("clock source %s does not switch: %08x %08x", name, camera.read(source), camera.read(source + 4));
  return ok;
}

bool runPll() {
  camera.write(pllOperation, 1);
  if (!until([&] { return camera.read(pllMode) & pllLocked; }, 1000)) { LOG("PLL does not lock: mode %08x status %08x", camera.read(pllMode), camera.read(pllStatus)); return false; }
  camera.write(pllUser, camera.read(pllUser) | 7);
  camera.write(pllMode, camera.read(pllMode) | pllOutput);
  return true;
}
void stopPll() {
  camera.write(pllMode, camera.read(pllMode) & ~pllOutput);
  camera.write(pllUser, camera.read(pllUser) & ~7u);
  camera.write(pllOperation, 0);
  camera.write(pllMode, camera.read(pllMode) | pllNotReset);
}
bool startPll() {
  if ((camera.read(pllOperation) & 1) && (camera.read(pllMode) & pllOutput)) { LOG("PLL already runs: L %x user %08x", camera.read(pllL), camera.read(pllUser)); return true; }
  // 19.2 MHz × 62.5 = 1200 MHz；输出另外除以 2 和 3
  constexpr uint32_t config[] = {0x20485699, 0x00002261, 0x329a699c}, user[] = {0x00003100, 0x00000805, 0};
  camera.write(pllL, 0x3e);
  camera.write(pllCalibration, 0x44);
  camera.write(pllFraction, 0x8000);
  for (unsigned i = 0; i < 3; i++) { camera.write(pllConfig + 4 * i, config[i]); camera.write(pllUser + 4 * i, user[i]); }
  camera.write(pllMode, camera.read(pllMode) | pllBypassLatch);
  stopPll();
  if (!(camera.read(pllStatus) & pllCalibrated)) { if (!runPll()) return false; stopPll(); }     // 第一次运行是校准
  return runPll();
}

bool switchPower(bool on) {
  if (on) {
    // 等待时间与 Linux 相同；清掉由硬件控制的两位
    const uint32_t value = (camera.read(powerSwitch) & ~0xfff006u) | 2u << 20 | 8u << 16 | 2u << 12;
    camera.write(powerSwitch, value);
    camera.write(powerSwitch, value & ~1u);
  } else camera.write(powerSwitch, camera.read(powerSwitch) | 1);
  const bool ok = until([&] { return camera.read(powerSwitch + 4) & (on ? 1u << 16 : 1u << 15); }, 2000);
  LOG("camera power %s: %08x %08x%s", on ? "on" : "off", camera.read(powerSwitch), camera.read(powerSwitch + 4), ok ? "" : ", NOT confirmed");
  return ok;
}

// ---- 引脚。每个引脚一页；37 到 73 在南区，其余在北区（pinctrl-sm8250.c）----
constexpr uint64_t north = 0xf900000, south = 0xf500000;
uint64_t pinAddress(unsigned pin) { return (pin == 37 || pin == 38 || pin == 39 || pin == 42 || pin == 73 ? south : north) + pin * 0x1000ull; }
enum PinMode : uint32_t { pinPullDown = 1, pinPullUp = 3, pinFirstFunction = 1u << 2, pinStrength2 = 0, pinStrength4 = 1u << 6, pinOutput = 1u << 9 };

bool setPin(unsigned pin, uint32_t mode, int level = -1) {
  Registers page;
  if (!page.adopt(mapPhysical(pinAddress(pin), 0x1000, 0))) return false;
  if (level >= 0) page.write(4, level ? 2 : 0);
  page.write(0, mode);
  const bool ok = (page.read(0) & 0x3ff) == mode;
  if (!ok) LOG("pin %u: wrote %03x, reads %03x", pin, mode, page.read(0));
  page.release();
  return ok;
}

void lookPin(unsigned pin, const char *name) {
  Registers page;
  if (page.adopt(mapPhysical(pinAddress(pin), 0x1000))) LOG("pin %u %s: %03x level %x", pin, name, page.read(0), page.read(4));
  page.release();
}

void lookSupply(const char *name) {
  command_entry entry;
  uint32_t first = 0, second = 0;
  if (!rpmh.find(name, &entry)) return LOG("%s is not in the command database", name);
  const bool a = rpmh.read(entry.address, &first), b = rpmh.read(entry.address + 4, &second);
  LOG("%s at %05x: %s%08x, next %s%08x", name, entry.address, a ? "" : "no answer ", first, b ? "" : "no answer ", second);
}

bool startRpmh() {
  static bool started;
  return started || (started = rpmh.start());
}

// 时钟越快，需要的电压档位越高。数值来自安卓内核 camcc-kona.c 的 rate_max：PLL 到 1200 MHz 要 mx 不低于 192，
// 400 MHz 的总线时钟要 mmcx 不低于 128。mx 要先升后降，它不能低于 mmcx。其他部分也在用这两路，所以只升不降，用完恢复
struct Level { const char *name; uint32_t least; loan share; };       // share 见 CameraLogic.h
Level levels[] = {{"mx.lvl", 192, {}}, {"mmcx.lvl", 128, {}}};

void lookLevel(const Level &level) {
  command_entry entry;
  uint32_t now = 0;
  if (!rpmh.find(level.name, &entry)) return LOG("%s is not in the command database", level.name);
  const bool answered = rpmh.read(entry.address, &now);
  char table[96] = "";
  for (uint32_t i = 0, used = 0; i < entry.length / 2 && used < sizeof(table) - 8; i++)
    used += static_cast<uint32_t>(snprintf(table + used, sizeof(table) - used, " %u", entry.data[2 * i] | entry.data[2 * i + 1] << 8));
  LOG("%s at %05x: %snumber %u of%s", level.name, entry.address, answered ? "" : "no answer ", now, table);
}

// 写入没有得到应答时读回来看，读到的就是要写的也算成功
bool setLevel(Level &level, uint32_t address, bool up, uint32_t now, uint32_t then) {
  const RpmhCommand command = {address, then};
  uint32_t after = 0;
  loan_try(&level.share, up, now, then);
  const bool ok = rpmh.write(&command, 1) || (rpmh.read(address, &after) && after == then);
  loan_tried(&level.share, up, ok);
  return ok;
}

void lowerLevels() {
  for (unsigned i = sizeof(levels) / sizeof(*levels); i--;) {
    Level &level = levels[i];
    command_entry entry;
    uint32_t now = 0;
    if (level.share.state == LOAN_NONE) continue;
    const uint32_t before = level.share.without, raised = level.share.with;
    const bool read = rpmh.find(level.name, &entry) && rpmh.read(entry.address, &now), known = loan_settle(&level.share, read, now);
    if (known && level.share.state == LOAN_NONE) continue;
    if (read && known && now != raised) {               // 别人后来又改过，那是他要的档位，不能替他改回去
      LOG("%s is %u instead of our %u, left alone", level.name, now, raised);
      level.share.state = LOAN_NONE;
      continue;
    }
    // 读不到，或者既不是升高前也不是升高后的值，就不动它，留着记录下次关闭再看
    if (!read || !known || !setLevel(level, entry.address, false, now, before))
      LOG("%s does NOT go back to %u, now %s%u, next close tries again", level.name, before, read ? "" : "no answer ", now);
  }
}
bool raiseLevels() {
  for (Level &level : levels) {
    command_entry entry;
    uint32_t now = 0;
    const int wanted = rpmh.find(level.name, &entry) ? level_index(entry.data, entry.length, level.least) : -1;
    const bool read = wanted >= 0 && rpmh.read(entry.address, &now);
    if (!read || !loan_settle(&level.share, read, now)) {
      LOG("%s: %s, now %u, level %u wanted", level.name, read ? "left in an UNKNOWN state" : "no answer", now, level.least);
      lowerLevels();
      return false;
    }
    if (level.share.state == LOAN_HELD && now >= static_cast<uint32_t>(wanted)) continue;       // 上次没有还掉，现在还在
    const uint32_t target = max(now, static_cast<uint32_t>(wanted));
    const bool raised = setLevel(level, entry.address, true, now, target);
    LOG("%s: number %u, now %u %s", level.name, now, target, raised ? "accepted" : "NOT confirmed");
    if (!raised) { lowerLevels(); return false; }
  }
  return true;
}

// 相机写内存经过的几段总线。MM0 和 MM1 上有屏幕的票。每段宽 32 字节，单位 KB/s，按 3264×2448、30 帧的两倍申请
struct Path { const char *name; bus_share share; };
Path paths[] = {{"MM0", {}}, {"MM1", {}}, {"MM2", {}}, {"MM3", {}}};
enum Memory { memoryDone, memoryLeft, memoryFailed };       // 要的带宽都有了，或者都还了；有几段被别人改过，关闭时原样留着；有几段没有得到确认
// 份额的记录见 CameraLogic.h：每次先读回来，再决定补上、保留还是归还。
// 按平板的设备树，会用到这几段的只有屏幕、视频解码器和相机。前两样我们没有投票的驱动，显示控制器自己投的在另一个请求组（rsc-disp）里；
// PCIe 和处理器用的是另外几段（Gts7lPcie.cpp）。所以开机以后只有相机会改，不需要一个大家共用的登记处
Memory power_memory(bool on) {
  constexpr uint32_t width = 32, average = 600000, peak = 1200000;
  Memory result = memoryDone;
  for (Path &path : paths) {
    if (!on && path.share.loan.state == LOAN_NONE) continue;
    command_entry entry = {};
    uint32_t now = 0, after = 0;
    const bool found = rpmh.find(path.name, &entry), read = found && rpmh.read(entry.address, &now);
    const uint32_t wanted = on && found ? bus_vote(&entry, width, average, peak) : 0;
    if (on && read && !wanted) { LOG("bus %s: no vote for this width", path.name); result = memoryFailed; continue; }
    RpmhCommand command = {entry.address, 0};
    const loan before = path.share.loan;
    const share_step step = on ? bus_share_add(&path.share, read, now, wanted, &command.value) : bus_share_remove(&path.share, read, now, &command.value);
    if (step == SHARE_DONE) continue;
    if (step == SHARE_ENOUGH) { LOG("bus %s: %08x was changed by someone else, enough for the camera (%08x), nothing added", path.name, now, path.share.enough); continue; }
    if (step == SHARE_LEFT) {
      LOG("bus %s: %08x is NOT the %08x the camera left, NOT given back", path.name, now, before.with);
      if (result == memoryDone) result = memoryLeft;
      continue;
    }
    if (step == SHARE_STUCK) {
      LOG("bus %s: the vote cannot be read, NOT changed", path.name);
      result = memoryFailed;
      if (on) break;
      continue;
    }
    if (on && path.share.enough) LOG("bus %s: %08x was changed by someone else, NOT enough for the camera (%08x), adding to it", path.name, now, path.share.enough);
    const bool accepted = rpmh.write(&command, 1) || (rpmh.read(entry.address, &after) && bus_vote_same(after, command.value));
    loan_tried(&path.share.loan, on, accepted);
    if (on || !accepted) LOG("bus %s: %08x, now %08x %s", path.name, now, command.value, accepted ? "accepted" : "NOT confirmed");
    if (!accepted) result = memoryFailed;
  }
  return result;
}
void returnMemory() {
  switch (power_memory(false)) {
    case memoryDone: return LOG("bandwidth of the camera: given back");
    case memoryLeft: return LOG("bandwidth of the camera: changed by someone else, left as it is");
    case memoryFailed: return LOG("bandwidth of the camera is NOT given back, next close tries again");
  }
}
}  // namespace

void power_look() {
  if (!map()) return LOG("cannot map the clock registers");
  LOG("main clocks: ahb %08x, axi %08x, crystal %08x", main.read(mainAhb), main.read(mainAxi), main.read(mainCrystal));
  constexpr const char *supplies[] = {"MM0", "MM1", "MM2", "MM3", "ldoa5", "ldoa9"};
  if (startRpmh()) {
    for (const Level &level : levels) lookLevel(level);
    for (const char *name : supplies) lookSupply(name);
  }
  for (unsigned pin = 101; pin <= 108; pin++) lookPin(pin, "camera i2c");
  lookPin(37, "io supply");
  for (unsigned i = 0; i < camera_sensor_count; i++) {
    const sensor &s = camera_sensors[i];
    lookPin(s.analog_pin, s.name);
    lookPin(s.reset_pin, "reset");
    lookPin(s.clock_pin, "clock");
  }
}

bool power_open() {
  if (opened) return true;
  if (!map() || !startRpmh()) { LOG("cannot map the clock registers"); return false; }
  // CSIPHY 的两路供电。PCIe 用的是同样两路，值也相同（Gts7lPcie.cpp 的 portRails），所以不撤销
  constexpr struct { const char *name; uint32_t millivolts; } rails[] = {{"ldoa5", 880}, {"ldoa9", 1200}};
  for (const auto &rail : rails) {
    command_entry entry;
    if (!rpmh.find(rail.name, &entry)) { LOG("%s is not in the command database", rail.name); return false; }
    const RpmhCommand supply[] = {{entry.address, rail.millivolts}, {entry.address + 4, 1}};
    if (!rpmh.write(supply, 2)) { LOG("%s not confirmed", rail.name); return false; }
  }
  if (!raiseLevels()) return false;
  const bool votes = power_memory(true) == memoryDone;
  // 先开总线时钟，否则读相机时钟控制器会使整个系统停住
  bool ok = enable(main, mainAhb, "main ahb") && enable(main, mainCrystal, "main crystal");
  if (!ok) { returnMemory(); lowerLevels(); return false; }
  opened = true;                                       // 从这里起可以访问相机的时钟控制器，出错时由 power_close 收尾
  LOG("before: power %08x %08x, PLL mode %08x user %08x", camera.read(powerSwitch), camera.read(powerSwitch + 4), camera.read(pllMode), camera.read(pllUser));
  ok = enable(camera, powerSwitchClock, "power switch") && startPll() && switchPower(true);
  ok = ok && select(slowBusSource, pllHalf, 15, "slow bus") && enable(camera, controlBus, "control bus") && enableUnseen(camera, coreBus);
  ok = ok && select(dataBusSource, pllThird, 2, "data bus") && enable(camera, dataBus, "data bus") && enable(camera, dataBusCrystal, "data bus crystal");
  ok = ok && select(cci0Source, pllHalf, 32, "cci0") && enable(camera, cci0Clock, "cci0") && select(cci1Source, pllHalf, 32, "cci1") && enable(camera, cci1Clock, "cci1");
  for (unsigned pin = 101; pin <= 108 && ok; pin++) ok = setPin(pin, pinPullUp | pinFirstFunction | pinStrength2);
  if (!ok) { power_close(); return false; }
  // 通往内存的时钟要等相机的总供电和 CAMNOC 时钟都有了才转得起来，Linux 的 camss.c 也把它（cam_hf_axi）放在最后。
  // 读传感器编号用不到它，所以这里失败不影响，只是不能收画面
  const bool fast = enable(main, mainAxi, "main axi"), slow = enable(main, mainSlowAxi, "main slow axi");
  memoryReady = votes && fast;
  LOG("path to memory: votes %s, axi %08x, slow axi %08x%s", votes ? "accepted" : "NOT confirmed", main.read(mainAxi), main.read(mainSlowAxi), fast && slow ? "" : ", NOT running");
  return true;
}

bool power_memory_ready() { return opened && memoryReady; }

bool power_close() {
  if (!opened) return true;
  opened = memoryReady = false;
  enable(main, mainAxi, "", false);
  enable(main, mainSlowAxi, "", false);
  constexpr unsigned clocks[] = {cci0Clock, cci1Clock, dataBus, dataBusCrystal, coreBus, controlBus}, sources[] = {cci0Source, cci1Source, dataBusSource, slowBusSource};
  for (unsigned offset : clocks) enable(camera, offset, "", false);
  for (unsigned source : sources) select(source, crystal, 2, "idle");
  const bool off = switchPower(false);
  stopPll();
  returnMemory();
  lowerLevels();
  return off;
}

bool receiver_clocks(unsigned phy, bool on) {
  if (!opened) return false;                           // 总线时钟没开时访问寄存器会使整个系统停住
  const unsigned timerSource = phyTimerSource + phy * phyStride, timer = phyTimerClock + phy * phyStride, lanes = phyClock + phy * phyStride;
  const unsigned switches[] = {liteBus, liteData, liteClock, liteReceiver, liteDecoder, timer, lanes};
  if (!on) {
    for (unsigned offset : switches) enable(camera, offset, "", false);
    const unsigned sources[] = {liteSource, liteDecoderSource, receiverSource, timerSource};
    for (unsigned source : sources) select(source, crystal, 2, "idle");
    return true;
  }
  bool ok = select(receiverSource, pllThird, 2, "receiver") && select(liteSource, pllThird, 2, "ife") && select(liteDecoderSource, pllThird, 2, "csid") &&
            select(timerSource, pllHalf, 4, "phy timer");
  for (unsigned offset : switches) ok = ok && enable(camera, offset, "receiver");
  return ok;
}

bool sensor_supply(const sensor &s, bool on) {
  if (!opened) return false;
  bool ok = true;
  const sensor_power *steps = on ? s.on : s.off;
  for (unsigned i = 0; i < (on ? s.on_count : s.off_count); i++) {
    const sensor_power &step = steps[i];
    switch (step.kind) {
    case SENSOR_CLOCK: {
      const unsigned source = mclkSource + s.clock * mclkStride, clock = mclkClock + s.clock * mclkStride;
      if (step.level) ok &= setPin(s.clock_pin, pinFirstFunction | pinStrength4) && select(source, crystal, 2, "sensor") && enable(camera, clock, "sensor");
      else { enable(camera, clock, "", false); ok &= setPin(s.clock_pin, pinPullDown); }
      break;
    }
    case SENSOR_ANALOG: ok &= setPin(s.analog_pin, pinOutput | pinStrength2, step.level); break;
    case SENSOR_IO: ok &= setPin(s.io_pin, pinOutput | pinStrength2, step.level); break;
    case SENSOR_RESET: ok &= setPin(s.reset_pin, pinOutput | pinStrength2, step.level); break;
    case SENSOR_DIGITAL: break;                     // 设备树没有给这一路接线，由上面两路一起提供
    default: LOG("%s: unknown power step %u", s.name, step.kind);
    }
    IOSleep(step.delay_ms);
  }
  return ok;
}
