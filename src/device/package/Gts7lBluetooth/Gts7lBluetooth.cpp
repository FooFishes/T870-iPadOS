// SM-T870 的蓝牙：启动 QCA6390，再通过内核控制接口 com.apple.uart.sk.bluetooth 交给系统自己的蓝牙服务。
// 系统在 iPad 上用同名接口的 Skywalk 通道，这里用普通的套接字读写，见 board.toml 里 bluetoothd 的三处改动。
//
// 启动参数 gts7l-bluetooth：0 或没有，不接触硬件；1，只启动芯片；2，另外提供接口。
// 配对、密钥和各种用途都由系统处理，这里只搬运数据。系统为博通芯片准备的专用命令由 BluetoothProtocol.c 回答。
// 日志里只有命令和事件的编号，以及博通专用命令和被拒绝命令的前几个字节，没有别的设备的地址和名称
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
extern "C" {
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/termios.h>
}
#include "../Gts7lPcie/PcieDevice.h"
#include "BluetoothProtocol.h"
#include "SerialPort.h"

#define LOG(format, ...) IOLog("Gts7lBluetooth: " format "\n", ##__VA_ARGS__)

extern "C" uint8_t gts7l_bluetooth_patch_start[], gts7l_bluetooth_patch_end[], gts7l_bluetooth_settings_start[], gts7l_bluetooth_settings_end[];

namespace {
SerialPort port;
uint32_t mode;
constexpr uint8_t address[6] = {2, 0, 0, 0, 0, 2};                // 占位值，与 board.toml 的 mac-address-bluetooth0 相同
constexpr uint64_t enablePin = 0xf500000 + 76 * 0x1000;

// ---- 启动芯片 ----

struct bt_framer incoming, outgoing;
uint8_t received[SerialPort::batch];
unsigned receivedLength, receivedAt;

// 日志只记录前一部分
unsigned traced;
uint8_t lastCommand[9];  // 最近一条命令的开头，芯片拒绝它时用来记录参数

// 参数超过 5 字节的命令可能含有设备地址，不记录
void traceRefusal(uint8_t low, uint8_t high, uint8_t status) {
  if (!status || lastCommand[1] != low || lastCommand[2] != high || lastCommand[3] > 5) return;
  LOG("refused %02x%02x: %02x %02x %02x %02x %02x", high, low, lastCommand[4], lastCommand[5], lastCommand[6], lastCommand[7], lastCommand[8]);
}

void trace(const char *direction, const uint8_t *packet, uint32_t length) {
  if (traced >= 1200) return;
  if (packet[0] == BT_COMMAND) {
    const uint16_t opcode = static_cast<uint16_t>(packet[1] | packet[2] << 8);
    traced++;
    for (uint32_t i = 0; i < sizeof(lastCommand); i++) lastCommand[i] = i < length ? packet[i] : 0;
    // 厂商命令的内容用来弄清系统的要求；写地址的命令（fc01）除外
    if (opcode >> 10 == 0x3f && opcode != 0xfc01) LOG("%s command %04x, %u bytes: %02x %02x %02x %02x %02x %02x", direction, opcode, packet[3], length > 4 ? packet[4] : 0,
                                length > 5 ? packet[5] : 0, length > 6 ? packet[6] : 0, length > 7 ? packet[7] : 0, length > 8 ? packet[8] : 0, length > 9 ? packet[9] : 0);
    else LOG("%s command %04x, %u bytes", direction, opcode, packet[3]);
  } else if (packet[0] == BT_EVENT) {
    traced++;
    if (packet[1] == BT_COMPLETE && length > 6) {
      LOG("%s complete %02x%02x status %02x, %u bytes", direction, packet[5], packet[4], packet[6], length - 7);
      traceRefusal(packet[4], packet[5], packet[6]);
    } else if (packet[1] == BT_STATUS && length > 6) {
      LOG("%s status %02x%02x: %02x", direction, packet[6], packet[5], packet[3]);
      traceRefusal(packet[5], packet[6], packet[3]);
    } else LOG("%s event %02x, %u bytes", direction, packet[1], packet[2]);
  }
}

// 从芯片取下一个完整的包，内容在 incoming.packet 里
uint32_t nextPacket() {
  for (;;) {
    while (receivedAt < receivedLength) {
      const uint32_t length = bt_frame(&incoming, received[receivedAt++]);
      if (length) return length;
    }
    receivedAt = 0;
    if (!(receivedLength = port.receive(received))) return 0;
  }
}

template <typename Test> bool waitPacket(unsigned milliseconds, Test wanted) {
  uint64_t deadline;
  clock_interval_to_deadline(milliseconds, kMillisecondScale, &deadline);
  do {
    while (const uint32_t length = nextPacket()) {
      if (wanted(incoming.packet, length)) return true;
      trace("unexpected:", incoming.packet, length);
    }
    IOSleep(1);
  } while (mach_absolute_time() < deadline);
  return false;
}

// 丢掉已经收到的内容。上电和改变速率的时候，线上会有杂讯
void discard(unsigned milliseconds) {
  waitPacket(milliseconds, [](const uint8_t *, uint32_t) { return false; });
  incoming.have = 0;
}

bool sendCommand(uint16_t opcode, const void *parameters, uint8_t length) {
  uint8_t bytes[BT_COMMAND_BYTES];
  return port.send(bytes, bt_command(bytes, opcode, parameters, length));
}

bool ask(uint16_t opcode, const char *name, const void *parameters = nullptr, uint8_t count = 0) {
  uint8_t status = 0xff;
  const bool ok = sendCommand(opcode, parameters, count) && waitPacket(2000, [&](const uint8_t *event, uint32_t length) { return bt_answers(event, length, opcode, &status); });
  if (!ok || status) LOG("%s: %s, status %02x", name, ok ? "refused" : "no answer", status);
  return ok && !status;
}

bool power() {
  Registers pin;
  if (!pin.adopt(mapPhysical(enablePin, 0x1000, 0))) return false;
  pin.write(4, 0); pin.write(0, 1u << 9 | 1);                     // 输出，低电平
  IOSleep(100);
  pin.write(4, 2);
  LOG("enable pin %08x level %x", pin.read(0), pin.read(4));
  pin.release();
  IOSleep(150);                                                    // 芯片内部的程序启动
  return true;
}

bool download(const char *name, const uint8_t *file, size_t length, bool silent) {
  uint8_t parameters[QCA_SEGMENT + 2], result = 0xff;
  for (size_t at = 0; const uint8_t bytes = qca_segment(file, length, at, parameters); at += bytes) {
    if (!sendCommand(QCA_PATCH, parameters, static_cast<uint8_t>(bytes + 2))) { LOG("%s: stopped at %zu", name, at); return false; }
    if (silent && at + bytes < length) continue;
    const bool ok = waitPacket(3000, [&](const uint8_t *event, uint32_t size) { return qca_answers(event, size, QCA_SEND, &result); });
    if (!ok || result) { LOG("%s: segment at %zu: %s, result %02x", name, at, ok ? "refused" : "no answer", result); return false; }
  }
  LOG("%s: %zu bytes", name, length);
  return true;
}

size_t patchLength, settingsLength;
bool silentPatch;                                                  // 见 qca_patch_valid

// 只在开机时做一次
bool prepare() {
  patchLength = static_cast<size_t>(gts7l_bluetooth_patch_end - gts7l_bluetooth_patch_start);
  settingsLength = static_cast<size_t>(gts7l_bluetooth_settings_end - gts7l_bluetooth_settings_start);
  if (!qca_patch_valid(gts7l_bluetooth_patch_start, patchLength, &silentPatch) ||
      !qca_settings_prepare(gts7l_bluetooth_settings_start, settingsLength, address, QCA_SPEED_3200000)) { LOG("the firmware is missing or damaged"); return false; }
  // 芯片的供电和 Wi-Fi 共用，由 PCIe 的第 2 步打开；蓝牙自己只另外需要开关引脚和串口（本机设备树的 bt_qca6390，Linux 的 pwrseq-qcom-wcn 也是这样分的）。
  // 所以链路没有建立时照样启动，但要等 PCIe 的几次重试都结束：重试会再次操作 Wi-Fi 的开关，它和蓝牙的开关要相隔 100 毫秒以上
  const bool link = pcie::connect();
  if (!link && !pcie::powered()) { LOG("the supplies shared with Wi-Fi are off"); return false; }
  if (!link) LOG("the link to Wi-Fi is down, continuing with the shared supplies");
  return port.start();
}

bool bootChip() {
  receivedAt = receivedLength = 0;
  if (!port.setSpeed(115200) || !power()) return false;

  struct qca_version version = {};
  constexpr uint8_t tellVersion = QCA_TELL_VERSION;
  bool ok = false;
  for (int i = 0; i < 3 && !ok; i++) {
    discard(5);
    ok = sendCommand(QCA_PATCH, &tellVersion, 1) && waitPacket(1000, [&](const uint8_t *event, uint32_t length) { return qca_read_version(event, length, &version); });
  }
  if (!ok) { LOG("the chip does not answer, %u bytes lost", incoming.lost); port.logState("version"); return false; }
  LOG("product %08x patch %04x rom %04x chip %08x, firmware %02x", version.product, version.patch, version.rom, version.chip, qca_file_version(&version));
  if (qca_file_version(&version) != 0x20) { LOG("the firmware does not belong to this chip"); return false; }

  // 芯片收到后立即改用新的速率，这期间不能让它发送
  constexpr uint8_t speed = QCA_SPEED_3200000;
  port.hold(true);
  ok = sendCommand(QCA_SPEED, &speed, 1);
  IOSleep(20);
  ok = ok && port.setSpeed(3200000);
  port.hold(false);
  if (!ok) return false;
  discard(300);                                                    // Linux 对这颗芯片也等这么久
  if (!download("firmware", gts7l_bluetooth_patch_start, patchLength, silentPatch)) { port.logState("firmware"); return false; }
  IOSleep(10);
  if (!download("settings", gts7l_bluetooth_settings_start, settingsLength, false)) return false;
  constexpr uint8_t quiet[] = {0x14, 0};                          // 否则芯片会不断发来调试记录
  if (!ask(QCA_LOGGING, "logging", quiet, sizeof(quiet)) || !ask(BT_RESET, "reset") || !ask(BT_READ_VERSION, "version")) return false;
  const uint8_t *v = incoming.packet;
  LOG("ready: HCI %u.%04x LMP %u.%04x maker %u", v[7], v[8] | v[9] << 8, v[10], v[13] | v[14] << 8, v[11] | v[12] << 8);
  return true;
}

// 开机和出错以后都从这里开始。只涉及蓝牙自己的部分：开关引脚、串口和芯片里的固件。和 Wi-Fi 共用的供电不动，
// 芯片上的 Wi-Fi 也不受影响（Linux 的 hci_qca.c 在命令没有回答时同样只重启蓝牙这一半）
bool startChip() {
  for (int i = 0; i < 3; i++) {
    if (i) IOSleep(2000);
    if (port.recover() && bootChip()) return true;
  }
  return false;
}

// ---- 系统的蓝牙服务连接的接口 ----

kern_ctl_ref control;
IOLock *lock;                                                      // 保护下面几项
uint32_t client;                                                   // 连接的编号，0 表示没有
uint32_t queueHead, queueTail;
bool restart;                                                      // 刚断开，丢掉以前没拼完、没交出去的包，见 bt_relay_restart
bool broken;                                                       // 芯片或串口出错而且还没有恢复：不接受连接和数据
bool wanted;                                                       // 这期间有人想用，可以再试一次
uint32_t queuePeak, queueWaits, queueLongest;                      // 队列里最多有多少字节；系统因为队列满而等待的次数，最长一次有多少毫秒
constexpr unsigned queueBytes = 32768;                             // 2 的整数次方
uint8_t queue[queueBytes];                                         // 系统写入、还没有处理的字节

int awake;
void pause(uint32_t milliseconds) {
  uint64_t until;
  clock_interval_to_deadline(milliseconds, kMillisecondScale, &until);
  assert_wait_deadline(&awake, THREAD_UNINT, until);
  if (__atomic_exchange_n(&awake, 0, __ATOMIC_ACQ_REL)) clear_wait(current_thread(), THREAD_AWAKENED);
  thread_block(THREAD_CONTINUE_NULL);
}
void wake() {
  __atomic_store_n(&awake, 1, __ATOMIC_RELEASE);
  thread_wakeup(&awake);
}

uint64_t milliseconds() {
  uint64_t value;
  absolutetime_to_nanoseconds(mach_absolute_time(), &value);
  return value / 1000000;
}

errno_t connectClient(kern_ctl_ref, struct sockaddr_ctl *address, void **) {
  IOLockLock(lock);
  const errno_t error = broken ? ENXIO : client ? EBUSY : 0;
  if (broken) wanted = true;
  if (!error) { client = address->sc_unit; queueHead = queueTail = 0; }
  IOLockUnlock(lock);
  LOG("%s: %s", proc_best_name(current_proc()), !error ? "connected" : error == EBUSY ? "refused, already in use" : "refused, the chip has failed");
  if (error != EBUSY) wake();
  return error;
}
errno_t disconnectClient(kern_ctl_ref, uint32_t unit, void *) {
  IOLockLock(lock);
  if (client == unit) { client = 0; queueHead = queueTail = 0; restart = true; }
  IOLockUnlock(lock);
  LOG("disconnected");
  wake();
  return 0;
}
errno_t receiveClient(kern_ctl_ref, uint32_t unit, void *, mbuf_t packet, int) {
  size_t length = 0;
  for (mbuf_t part = packet; part; part = mbuf_next(part)) length += mbuf_len(part);
  errno_t error = ENOBUFS;
  const uint64_t began = milliseconds();
  for (int i = 0; i < 1000 && length <= queueBytes && error == ENOBUFS; i++) {
    if (i) IOSleep(1);
    IOLockLock(lock);
    if (client != unit) error = ENOTCONN;                          // 等待的时候断开了：队列已经属于后一个连接
    else if (broken) { error = EIO; wanted = true; }
    else if (queueBytes - (queueHead - queueTail) >= length) {
      for (size_t at = 0; at < length;) {
        const uint32_t to = queueHead % queueBytes;
        const size_t bytes = min(length - at, queueBytes - to);
        mbuf_copydata(packet, at, bytes, queue + to);
        queueHead += static_cast<uint32_t>(bytes); at += bytes;
      }
      error = 0;
      if (queueHead - queueTail > queuePeak) queuePeak = queueHead - queueTail;
    }
    if (!i) queueWaits += error == ENOBUFS;
    else if (milliseconds() - began > queueLongest) queueLongest = static_cast<uint32_t>(milliseconds() - began);
    IOLockUnlock(lock);
  }
  mbuf_freem(packet);
  if (error == ENOBUFS) LOG("%zu bytes from the system were not accepted", length);
  if (error != ENOBUFS && error != ENOTCONN) wake();
  return error;
}
// 系统按串口的习惯读取和设置 termios。速率由驱动决定，这里只需要接受
errno_t readOption(kern_ctl_ref, uint32_t, void *, int option, void *data, size_t *length) {
  LOG("option %08x read, %zu bytes", option, *length);
  if (static_cast<unsigned long>(static_cast<unsigned>(option)) != TIOCGETA) return ENOPROTOOPT;
  if (data) bzero(data, *length);
  return 0;
}
errno_t writeOption(kern_ctl_ref, uint32_t, void *, int option, void *, size_t length) {
  LOG("option %08x written, %zu bytes", option, length);
  return static_cast<unsigned long>(static_cast<unsigned>(option)) == TIOCSETA ? 0 : ENOPROTOOPT;
}

// ---- 搬运，见 BluetoothProtocol.h ----

uint32_t fromSystem(uint8_t **packet) {
  uint32_t length = 0;
  IOLockLock(lock);
  while (!restart && !length && queueTail != queueHead) length = bt_frame(&outgoing, queue[queueTail++ % queueBytes]);
  IOLockUnlock(lock);
  *packet = outgoing.packet;
  if (length) trace("system:", outgoing.packet, length);
  return length;
}
uint32_t fromChip(uint8_t **packet) {
  const uint32_t length = broken ? 0 : nextPacket();
  *packet = incoming.packet;
  if (length) trace("chip:", incoming.packet, length);
  return length;
}
bool sending() { return port.sending() || port.failed() || broken; }   // 出错以后不再取系统的命令，见 repair
void send(const uint8_t *packet, uint32_t length) {
  if (!port.begin(packet, length)) LOG("a packet of %u bytes was not sent", length);
  // 短的包不到 0.2 毫秒就能发完，在这里等；长的包发送期间先做别的
  for (int i = 0; length <= 64 && i < 25 && port.sending(); i++) IODelay(20);
}
bool deliver(const uint8_t *packet, uint32_t length) {
  IOLockLock(lock);
  const uint32_t unit = restart ? 0 : client;
  IOLockUnlock(lock);
  if (!unit) return true;                                          // 蓝牙服务已经断开，这些包没有人要
  const errno_t error = ctl_enqueuedata(control, unit, const_cast<uint8_t *>(packet), length, 0);
  if (error == ENOBUFS || error == ENOMEM) return false;
  if (error) LOG("a packet of %u bytes was not delivered: %d", length, error);
  return true;
}
constexpr struct bt_relay_port relayPort = {.from_system = fromSystem, .from_chip = fromChip, .sending = sending, .send = send, .deliver = deliver};
struct bt_relay relay;

// 有包没有发完、没有收好，或者芯片没有复位成功：停止收发，重启芯片，再告诉系统要重新初始化。重启不成功，或者不到一分钟又出错，就一直停用，
// 此后有人想用时再试。每分钟最多试一轮
uint64_t nextRepair;
void repair() {
  // 前一个连接已经结束，后一个的命令还没有发给芯片：重启成功就等于划清了界限，后一个不需要知道
  const bool between = relay.clearing && !broken;
  LOG("restarting the chip: %s", port.failed() ? "the serial port failed" : broken ? "trying again" : "it did not confirm a reset");
  IOLockLock(lock);
  wanted = false;
  if (!between) { broken = true; queueHead = queueTail = 0; outgoing.have = 0; }
  IOLockUnlock(lock);
  const bool early = milliseconds() < nextRepair, ok = !early && startChip();
  if (!early) nextRepair = milliseconds() + 60000;
  IOLockLock(lock);
  broken = !ok;
  if (!ok) queueHead = queueTail = 0;
  bt_relay_revive(&relay, client && !(between && ok));
  IOLockUnlock(lock);
  LOG("%s", ok ? "the chip works again" : "the chip did not recover, the interface is disabled");
}

[[noreturn]] void relayForever() {
  constexpr unsigned period = 60000;
  uint32_t rounds = 0;
  uint64_t nextReport = 0;
  for (;; rounds++) {
    IOLockLock(lock);
    const bool fresh = restart;
    if (fresh) { restart = false; outgoing.have = 0; }
    relay.connected = client;
    const bool again = broken && wanted;
    const uint32_t peak = queuePeak, waits = queueWaits, longest = queueLongest;
    IOLockUnlock(lock);
    if (fresh) bt_relay_restart(&relay);
    if (!broken ? port.failed() || relay.failed : again && milliseconds() >= nextRepair) repair();
    const uint64_t now = milliseconds();
    const uint32_t wait = bt_relay_step(&relay, &relayPort, now);
    if (now >= nextReport) {
      if (nextReport) LOG("%u rounds in a minute, %u devices, the system was slow to read %u times, longest %u ms; its queue held up to %u bytes and was full %u times, longest %u ms",
                          rounds, relay.links, relay.stalls, relay.longest, peak, waits, longest);
      nextReport = now + period;
      rounds = 0;
    }
    if (wait) pause(broken ? 100 : wait);
  }
}

void run(void *, wait_result_t) {
  if (!prepare() || !startChip()) { LOG("not started"); return; }
  if (mode < 2) return;

  if (!(lock = IOLockAlloc())) { LOG("no memory for the interface"); return; }
  struct kern_ctl_reg registration = {};
  strlcpy(registration.ctl_name, "com.apple.uart.sk.bluetooth", sizeof(registration.ctl_name));
  registration.ctl_flags = CTL_FLAG_REG_SOCK_STREAM;
  registration.ctl_sendsize = registration.ctl_recvsize = 65536;
  registration.ctl_connect = connectClient; registration.ctl_disconnect = disconnectClient; registration.ctl_send = receiveClient;
  registration.ctl_getopt = readOption; registration.ctl_setopt = writeOption;
  const errno_t error = ctl_register(&registration, &control);
  if (error) { LOG("cannot register the interface: %d", error); return; }
  LOG("interface registered");

  relayForever();
}
}  // namespace

// 由 Gts7lPlatform 在 bsd_init 里调用
extern "C" void gts7l_bluetooth_start(void) {
  if (!PE_parse_boot_argn("gts7l-bluetooth", &mode, sizeof(mode)) || !mode) return;
  // 蓝牙服务从设备树的节点上读地址，读不到就退出
  if (IORegistryEntry *node = mode >= 2 ? IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane) : nullptr) {
    node->setProperty("local-mac-address", const_cast<uint8_t *>(address), sizeof(address));
    node->release();
  } else if (mode >= 2) LOG("no bluetooth node in the device tree");
  thread_t thread;
  if (kernel_thread_start(run, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
