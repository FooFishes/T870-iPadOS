// SPDX-License-Identifier: MIT
// SM-T870 的 0 号 PCIe 控制器，另一端是 Wi-Fi 芯片 QCA6390。
//
// 启动参数 gts7l-pcie，数字越大走得越远：
//   0 或没有   不接触硬件
//   1          读供电、引脚、时钟的状态，什么都不改
//   2          另外给网卡和总线供电
//   3          另外打开控制器的电源和时钟，初始化 PHY
//   4          另外启动网卡，建立链路，读出它的编号
//   5          另外给网卡分配地址，读它自己的寄存器
//
// CX 供电的档位由引导程序设好，存储、显示和 GPU 都靠它，这里只读不改。
// 每一步开始前先写一行日志。寄存器访问出错会使内核停止，最后一行日志就是停下的位置。
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "PcieDevice.h"
#include "Rpmh.h"

#define LOG(format, ...) IOLog("Gts7lPcie: " format "\n", ##__VA_ARGS__)

extern "C" void gts7l_clock_vote(uint32_t bits);  // Gts7lPlatform

namespace {
Rpmh rpmh;
Registers clocks, control, phy, port, configuration, device;

// 数值来自本机设备树的 qcom,pcie@1c00000 和 qcom,cnss-qca6490
constexpr uint64_t clocksBase = 0x100000, controlBase = 0x1c00000, phyBase = 0x1c06000, portBase = 0x60000000, configurationBase = 0x60100000,
                   memoryBase = 0x60300000, memoryEnd = 0x64000000;

struct Rail { const char *name, *use; uint32_t millivolts; };
constexpr Rail portRails[] = {{"ldoa5", "PHY", 880}, {"ldoa9", "PHY PLL", 1200}};
constexpr Rail radioRails[] = {
  {"smpa6", "core", 950}, {"smpa4", "io", 1800}, {"smpa5", "radio 1", 2040}, {"smpc8", "radio 2", 1350}, {"ldoc5", "antenna switch", 1800},
};
struct Bus { const char *name; uint32_t bytes; };
constexpr Bus buses[] = {{"SN6", 8}, {"SN9", 16}, {"SN12", 16}};
constexpr uint32_t deviceSize = 0x100000;
constexpr uint32_t averageBandwidth = 500000, peakBandwidth = 800000;

// 引脚控制器每个引脚一页。北区和南区的位置不同
struct Pin { const char *name; uint64_t address; };
constexpr Pin reset = {"PERST", 0xf900000 + 79 * 0x1000}, clockRequest = {"CLKREQ", 0xf900000 + 80 * 0x1000}, wake = {"WAKE", 0xf900000 + 81 * 0x1000},
              radioEnable = {"WLAN_EN", 0xf500000 + 90 * 0x1000};
enum : uint32_t { pullDown = 1, pullUp = 3, firstFunction = 1u << 2, strength16 = 7u << 6, outputEnabled = 1u << 9 };

enum ClockRegister : unsigned {
  coreReset = 0x6b000, powerSwitch = 0x6b004, auxiliarySource = 0x6b038, phyReset = 0x6c01c, referenceSource = 0x6f014, phyReference = 0x6f02c,
  radioReference = 0x8c004, memoryUnit = 0x8d058, networkUnit = 0x9000c,
};
enum ControlRegister : unsigned {
  systemControl = 0x00, powerManagement = 0x20, phyControl = 0x40, resetControl = 0x174, writeHalt = 0x1a8, training = 0x1b0,
  portAddress = 0x350, spaceSize = 0x358, translationAddress = 0x634, deviceType = 0x1000, streamTable = 0x2000, streamControl = 0x2c00,
};
enum PortRegister : unsigned {
  identity = 0x00, command = 0x04, classCode = 0x08, firstWindow = 0x10, busNumbers = 0x18, linkCapabilities = 0x7c, linkStatus = 0x80,
  linkControl2 = 0xa0, messageAddress = 0x820, messageEnable = 0x828, messageMask = 0x82c, messageStatus = 0x830, protection = 0x8bc, translation = 0x1000,
};
constexpr unsigned phyStatus = 0x814;

bool configure(const Pin &pin, uint32_t mode, int level) {
  Registers page;
  if (!page.adopt(mapPhysical(pin.address, 0x1000, 0))) return false;
  if (level >= 0) page.write(4, level ? 2 : 0);
  page.write(0, mode);
  LOG("%s %03x level %x", pin.name, page.read(0), page.read(4));
  page.release();
  return true;
}

void logPin(const Pin &pin) {
  Registers page;
  if (page.adopt(mapPhysical(pin.address, 0x1000))) LOG("%s %03x level %x", pin.name, page.read(0), page.read(4));
  page.release();
}

void logRail(const char *name) {
  struct command_entry entry;
  uint32_t level = 0, on = 0;
  if (!rpmh.find(name, &entry)) return LOG("%s is not in the command database", name);
  const bool read = rpmh.read(entry.address, &level) && rpmh.read(entry.address + 4, &on);
  LOG("%s at %05x: %s %u, on %x", name, entry.address, read ? "level" : "no answer", level, on);
}

void logState() {
  LOG("switch %08x resets %x %x, aux %08x/%08x, reference %08x/%08x %08x, clock reference %08x, units %08x %08x, votes %08x %08x", clocks.read(powerSwitch),
      clocks.read(coreReset), clocks.read(phyReset), clocks.read(auxiliarySource), clocks.read(auxiliarySource + 4), clocks.read(referenceSource),
      clocks.read(referenceSource + 4), clocks.read(phyReference), clocks.read(radioReference), clocks.read(memoryUnit), clocks.read(networkUnit),
      clocks.read(0x52008), clocks.read(0x52018));
}

template <unsigned N> bool supply(const Rail (&rails)[N]) {
  RpmhCommand commands[2 * N];
  for (unsigned i = 0; i < N; i++) {
    struct command_entry entry;
    if (!rpmh.find(rails[i].name, &entry)) { LOG("%s is not in the command database", rails[i].name); return false; }
    commands[2 * i] = {entry.address, rails[i].millivolts};
    commands[2 * i + 1] = {entry.address + 4, 1};
  }
  const bool ok = rpmh.write(commands, 2 * N);
  for (const Rail &rail : rails) logRail(rail.name);
  LOG("%s supplies: %s", rails[0].use, ok ? "on" : "NOT confirmed");
  return ok;
}

bool openBuses() {
  for (const Bus &bus : buses) {
    struct command_entry entry;
    const uint32_t vote = rpmh.find(bus.name, &entry) ? bus_vote(&entry, bus.bytes, averageBandwidth, peakBandwidth) : 0;
    const RpmhCommand command = {entry.address, vote};
    const bool ok = vote && rpmh.write(&command, 1);
    LOG("bus %s at %05x: vote %08x %s", bus.name, vote ? entry.address : 0, vote, ok ? "accepted" : "FAILED");
    if (!ok) return false;
  }
  return true;
}

bool open(Registers &window, uint64_t address, uint64_t size) { return window.base || window.adopt(mapPhysical(address, size, 0)); }   // 再来一次时已经映射好了

bool thisChip() {
  static int known = -1;
  if (known < 0) known = isThisChip();
  return known;
}

// 处理器到内存的几段总线，用 Linux 为最高频配的带宽。和 PCIe 的投票用同一个硬件，所以放在这里，但不依赖 PCIe：先来的线程打开它。
// 处理器跟随负载时，gts7l_memory_vote 让前三票在最高和启动时读到的值之间切换。不低于启动时的值，因为屏幕也靠它
struct ProcessorBus { Bus bus; uint32_t address, before, vote; bool seen, voted; };
ProcessorBus processorBuses[] = {{{"SH4", 32}, 0, 0, 0, false, false}, {{"SH0", 16}, 0, 0, 0, false, false}, {{"MC0", 4}, 0, 0, 0, false, false}, {{"ACV", 0}, 0, 0, 0, false, false}};
RpmhCommand fastVotes[3], slowVotes[3];
enum MemoryBus : int { memoryUnusable = -1, memoryWaiting = 0, memoryReady = 1 };
int memoryBus = memoryWaiting;

// 建立链路和处理器调频在两个线程上
bool busy;
struct Turn {
  Turn() { while (__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE)) IOSleep(1); }
  ~Turn() { __atomic_clear(&busy, __ATOMIC_RELEASE); }
};

// 还有哪一段没有成功，下次调用时再试。返回 false 表示这一段本机没有，或者启动时没有人投过票，不能降下来
bool openProcessorBus(ProcessorBus &b) {
  constexpr uint32_t bandwidth = 8368000, everyVote = 1u << 30 | 1u << 29, ourPriority = 1u << 3;
  struct command_entry entry;
  if (!rpmh.find(b.bus.name, &entry)) { LOG("%s is not in the command database", b.bus.name); return false; }
  // 原来的值只在投票之前读，之后读到的是自己的票
  if (!b.seen && !(b.seen = rpmh.read(entry.address, &b.before))) { LOG("memory bus %s at %05x: no answer", b.bus.name, entry.address); return true; }
  b.address = entry.address;
  b.vote = b.bus.bytes ? bus_vote(&entry, b.bus.bytes, 0, bandwidth) : everyVote | ourPriority;
  const RpmhCommand command = {b.address, b.vote};
  b.voted = b.vote && rpmh.write(&command, 1);
  LOG("memory bus %s at %05x: %08x, vote %08x %s", b.bus.name, b.address, b.before, b.vote, b.voted ? "accepted" : "FAILED");
  return b.vote && b.before & 1u << 29;
}

int openProcessorBuses() {
  const int known = __atomic_load_n(&memoryBus, __ATOMIC_ACQUIRE);
  if (known != memoryWaiting) return known;
  uint32_t wanted = 0;
  if (!PE_parse_boot_argn("gts7l-memory-bus", &wanted, sizeof(wanted)) || !wanted || !thisChip()) return memoryUnusable;
  Turn turn;
  if (memoryBus != memoryWaiting || !rpmh.start()) return memoryBus;
  bool usable = true, all = true;
  unsigned i = 0;
  for (ProcessorBus &b : processorBuses) {
    const bool switches = b.bus.bytes != 0, able = b.voted || openProcessorBus(b);
    if (!switches) continue;                                                              // ACV 只投一次，不随负载改变
    usable &= able; all &= b.voted;
    fastVotes[i] = {b.address, b.vote};
    slowVotes[i++] = {b.address, b.before | 1u << 30 | 1u << 29};
  }
  const int state = !usable ? memoryUnusable : all ? memoryReady : memoryWaiting;
  __atomic_store_n(&memoryBus, state, __ATOMIC_RELEASE);
  return state;
}

// 等寄存器里的几位变成想要的值，最多 20 毫秒
bool settles(const Registers &window, unsigned offset, uint32_t mask, uint32_t wanted, const char *what) {
  for (int i = 0; i < 2000; i++) {
    if ((window.read(offset) & mask) == wanted) return true;
    IODelay(10);
  }
  LOG("%s did not settle: %08x", what, window.read(offset));
  return false;
}

bool chooseSource(unsigned source, uint32_t setting, const char *what) {
  clocks.write(source + 4, setting);
  clocks.write(source, clocks.read(source) | 1);
  return settles(clocks, source, 1, 0, what);
}

void change(const Registers &window, unsigned offset, uint32_t clear, uint32_t set) { window.write(offset, (window.read(offset) & ~clear) | set); }

bool startController() {
  change(clocks, powerSwitch, 1, 0);
  if (!settles(clocks, powerSwitch, 1u << 31, 1u << 31, "power switch")) return false;
  if (!(clocks.read(0x52018) & 1)) change(clocks, 0x52018, 0, 1);                        // 600 MHz 的 GPLL0，通常已经打开
  // 辅助时钟 19.2 MHz，PHY 的参考时钟 100 MHz
  if (!chooseSource(auxiliarySource, 1, "auxiliary clock") || !chooseSource(referenceSource, 1u << 8 | 11, "reference clock")) return false;
  constexpr unsigned branches[] = {networkUnit, memoryUnit, radioReference, phyReference};
  for (unsigned branch : branches) change(clocks, branch, 0, 1);
  gts7l_clock_vote(0x2f);                                                                // 除 PHY 送来的时钟以外的五个
  if (!settles(clocks, phyReference, 1u << 31, 0, "PHY reference")) return false;
  clocks.write(coreReset, 1); clocks.write(phyReset, 1);
  IOSleep(2);
  clocks.write(coreReset, 0); clocks.write(phyReset, 0);
  IOSleep(2);
  logState();

  LOG("controller registers");
  control.write(deviceType, 4);                                                          // 根端口
  change(control, phyControl, 1, 0);
  // 空间设到最大，控制器才按完整的物理地址辨认自己的寄存器；设成 64 MiB 时它只看低 26 位，基址要写 0
  control.write(spaceSize, 0); control.write(spaceSize + 4, 1u << 31);
  control.write(portAddress, static_cast<uint32_t>(portBase)); control.write(portAddress + 4, 0);
  control.write(translationAddress, static_cast<uint32_t>(portBase) + translation); control.write(translationAddress + 4, 0);
  change(control, systemControl, 1u << 29, 0);
  change(control, resetControl, 0, 1u << 4);
  change(control, writeHalt, 0, 1u << 31);

  LOG("PHY, %u values", pcie_phy_setup_count);
  for (unsigned i = 0; i < pcie_phy_setup_count; i++) phy.write(pcie_phy_setup[i].offset, pcie_phy_setup[i].value);
  gts7l_clock_vote(1u << 4);
  if (!settles(phy, phyStatus, 1u << 6, 0, "PHY")) return false;
  LOG("PHY ready, status %08x", phy.read(phyStatus));
  return true;
}

// 把一段地址交给另一端：kind 4 是下一级总线的配置空间，0 是内存
void translate(unsigned index, uint32_t kind, uint64_t from, uint64_t last, uint32_t target) {
  const unsigned at = translation + 0x200 * index;
  port.write(at + 0x08, static_cast<uint32_t>(from)); port.write(at + 0x0c, 0); port.write(at + 0x10, static_cast<uint32_t>(last));
  port.write(at + 0x14, target); port.write(at + 0x18, 0);
  port.write(at, kind); port.write(at + 4, 1u << 31);
  settles(port, at + 4, 1u << 31, 1u << 31, "address window");
}

bool connectRadio() {
  LOG("root port %08x class %08x link %08x", port.read(identity), port.read(classCode), port.read(linkCapabilities));
  if (port.read(identity) == ~0u) return false;                                          // 访问没有落在控制器自己的寄存器上
  change(port, protection, 0, 1);
  port.write(firstWindow, 0); port.write(firstWindow + 4, 0);
  change(port, classCode, 0xffffff00, 0x06040000);
  change(port, linkControl2, 15, 1);                                                     // 设备树规定第一代速率
  change(port, protection, 1, 0);
  port.write(busNumbers, 0x00010100);
  port.write(0x20, static_cast<uint32_t>(memoryBase >> 16 | (memoryEnd - 1) >> 16 << 16));
  change(port, command, 0, 7);
  translate(0, 4, configurationBase, configurationBase + 0xfff, config_target(1, 0, 0));
  translate(1, 0, memoryBase, memoryEnd - 1, static_cast<uint32_t>(memoryBase));

  if (!configure(radioEnable, pullUp | strength16 | outputEnabled, 1)) return false;
  IOSleep(20);
  if (!configure(reset, pullDown | outputEnabled, 1)) return false;
  IOSleep(10);
  change(control, training, 0, 1u << 8);
  bool up = false;
  int waited = 0;
  for (; waited < 1000 && !up; waited += 5) { IOSleep(5); up = port.read(linkStatus) >> 29 & 1; }
  LOG("link %s after %d ms, status %08x, state %08x", up ? "up" : "DOWN", waited, port.read(linkStatus), port.read(0x728));
  return up;
}

bool openRpmh() {
  Turn turn;
  return rpmh.start();
}

bool supplied;                                                                           // 网卡的几路供电已经确认打开，以后不会关

// 走到第 steps 步为止；每一步都成功才返回 true。
// 失败后可以从头再来：各路供电和总线投的是同样的票，第 2 步先让网卡复位，第 3 步复位控制器和 PHY，然后重新设置
bool bringUp(unsigned steps) {
  LOG("step 1: state");
  if (!openRpmh() || !open(clocks, clocksBase, 0xa0000)) { LOG("cannot map the registers"); return false; }
  openProcessorBuses();
  logState();
  constexpr Pin pins[] = {reset, clockRequest, wake, radioEnable};
  for (const Pin &pin : pins) logPin(pin);
  logRail("cx.lvl");
  for (const Rail &rail : portRails) logRail(rail.name);
  for (const Rail &rail : radioRails) logRail(rail.name);
  if (steps < 2) return true;

  LOG("step 2: supplies");
  if (!configure(reset, pullDown | outputEnabled, 0) || !configure(clockRequest, pullUp | firstFunction, -1) || !configure(wake, pullUp, -1)) return false;
  if (!supply(portRails) || !supply(radioRails)) return false;
  supplied = true;
  if (!openBuses()) return false;
  if (steps < 3) return true;

  LOG("step 3: controller and PHY");
  if (!open(control, controlBase, 0x3000) || !open(phy, phyBase, 0x1000) || !startController()) return false;
  if (steps < 4) return true;

  LOG("step 4: link");
  if (!open(port, portBase, 0x2000) || !open(configuration, configurationBase, 0x1000) || !connectRadio()) return false;
  LOG("device %08x class %08x subsystem %08x", configuration.read(identity), configuration.read(classCode), configuration.read(0x2c));
  if (configuration.read(identity) == ~0u) return false;
  if (steps < 5) return true;

  LOG("step 5: device registers");
  configuration.write(firstWindow, ~0u);
  const uint32_t size = ~(configuration.read(firstWindow) & ~15u) + 1;
  configuration.write(firstWindow, static_cast<uint32_t>(memoryBase)); configuration.write(firstWindow + 4, 0);
  change(configuration, command, 0, 2);
  LOG("window %08x, size %x, command %08x", configuration.read(firstWindow), size, configuration.read(command));
  if (size != deviceSize || !open(device, memoryBase, size)) return false;
  LOG("host interface: length %x version %08x, chip %08x", device.read(0), device.read(8), device.read(0x224));
  return true;
}

enum pcie_result attempt(unsigned number) {
  if (!thisChip()) { LOG("not an SM8250"); return PCIE_IMPOSSIBLE; }
  if (number > 1) LOG("attempt %u of %u", number, static_cast<unsigned>(PCIE_TRIES));
  return bringUp(5) ? PCIE_READY : PCIE_FAILED;
}
void rest(unsigned milliseconds) { IOSleep(milliseconds); }

void run(void *parameter, wait_result_t) {
  const auto steps = static_cast<unsigned>(reinterpret_cast<uintptr_t>(parameter));
  if (steps >= 5) pcie::connect();                                                       // Wi-Fi 和蓝牙也会来，只能有一个线程在做
  else if (thisChip()) bringUp(steps);
  else LOG("not an SM8250");
}

// 控制器用设备编号的校验值查表，得到 SMMU 的编号
uint8_t checksum(uint16_t number) {
  uint8_t value = 0;
  for (int i = 15; i >= 0; i--) {
    const bool high = (value >> 7 ^ number >> i) & 1;
    value = static_cast<uint8_t>(value << 1);
    if (high) value ^= 7;
  }
  return value;
}
}  // namespace

bool pcie::connect() {
  // Wi-Fi 和蓝牙的线程都会来，后到的等先到的做完，包括失败以后的几次重试。全部失败以后不再动硬件，蓝牙可能已经在用同一颗芯片
  enum : UInt32 { untouched, working, failed, ready };
  static UInt32 state = untouched;
  if (OSCompareAndSwap(untouched, working, &state)) __atomic_store_n(&state, pcie_persist(attempt, rest) ? ready : failed, __ATOMIC_RELEASE);
  while (__atomic_load_n(&state, __ATOMIC_ACQUIRE) == working) IOSleep(5);
  return __atomic_load_n(&state, __ATOMIC_ACQUIRE) == ready;
}

bool pcie::powered() { return supplied; }

volatile uint8_t *pcie::window(uint32_t *size) {
  *size = deviceSize;
  return reinterpret_cast<volatile uint8_t *>(device.base);
}

uint32_t pcie::read(unsigned offset, unsigned size) {
  const uint32_t word = configuration.read(offset & 0xffc);
  return size == 4 ? word : word >> 8 * (offset & 3) & ((1u << 8 * size) - 1);
}

void pcie::write(unsigned offset, unsigned size, uint32_t value) {
  if (size == 4) return configuration.write(offset & 0xffc, value);
  // 命令和状态在同一个字里，状态位写 1 会清除，所以只写需要的那几个字节
  const volatile uint32_t *word = configuration.base + (offset & 0xffc) / 4;
  auto *bytes = reinterpret_cast<volatile uint8_t *>(const_cast<uint32_t *>(word)) + (offset & 3);
  if (size == 2) *reinterpret_cast<volatile uint16_t *>(bytes) = static_cast<uint16_t>(value);
  else *bytes = static_cast<uint8_t>(value);
  barrier();
}

unsigned pcie::capability(uint8_t wanted) {
  unsigned at = read(0x34, 1);
  for (int i = 0; i < 48 && at >= 0x40; i++, at = read(at + 1, 1))
    if (read(at, 1) == wanted) return at;
  return 0;
}

void pcie::openStreams() {
  // 设备树的 iommu-map：根端口（0）用 0 号，网卡（0x100）用 1 号，都从 0x1c00 算起
  change(control, streamControl, 1, 0);
  for (unsigned i = 0; i < 256; i++) control.write(streamTable + 4 * i, 0);
  control.write(streamTable + 4 * checksum(0), 0);
  control.write(streamTable + 4 * checksum(0x100), 0x100u << 16 | 1u << 8);
  LOG("streams: control %08x, entry %u %08x", control.read(streamControl), checksum(0x100), control.read(streamTable + 4 * checksum(0x100)));
}

void pcie::openMessages(uint32_t address) {
  port.write(messageAddress, address); port.write(messageAddress + 4, 0);
  port.write(messageStatus, ~0u);
  port.write(messageMask, 0);
  port.write(messageEnable, ~0u);
}

uint32_t pcie::takeMessages() {
  const uint32_t pending = port.read(messageStatus);
  if (pending) port.write(messageStatus, pending);
  return pending;
}

void pcie::logErrors() {
  LOG("link %08x, root port %08x, device %08x, control %08x", port.read(linkStatus), port.read(command), configuration.read(command), control.read(systemControl));
}

// 只能在线程里调用。1 表示硬件已经确认；0 表示这次没有成功，可以再试；-1 表示 gts7l-memory-bus 没有打开，或者本机不能用
extern "C" int gts7l_memory_vote(bool fast) {
  const int state = openProcessorBuses();
  return state == memoryReady ? rpmh.write(fast ? fastVotes : slowVotes, 3) : state;
}

// 由 Gts7lPlatform 在 bsd_init 里调用
extern "C" void gts7l_pcie_start(void) {
  uint32_t steps = 0;
  if (!PE_parse_boot_argn("gts7l-pcie", &steps, sizeof(steps)) || !steps) return;
  thread_t thread;
  if (kernel_thread_start(run, reinterpret_cast<void *>(static_cast<uintptr_t>(steps)), &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
