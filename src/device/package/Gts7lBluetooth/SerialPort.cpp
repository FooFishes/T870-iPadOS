#include "SerialPort.h"
#include <IOKit/IOLib.h>

#define LOG(format, ...) IOLog("Gts7lBluetooth: " format "\n", ##__VA_ARGS__)

extern "C" void gts7l_clock_vote(uint32_t bits);                 // Gts7lPlatform
extern "C" bool gts7l_serial_group_open(void);                   // Gts7lTouch/I2cBus.cpp

namespace {
constexpr uint64_t engineBase = 0x998000, groupBase = 0x9c0000, clocksBase = 0x117000, pins = 0xf900000;
constexpr unsigned clockVote = 16, clockStatus = 0x72c, sourceCommand = 0x730, sourceConfig = 0x734, sourceM = 0x738, sourceN = 0x73c, sourceD = 0x740;
constexpr uint32_t clockOff = 1u << 31;
constexpr uint32_t fromPll = 6u << 8 | 1, fractional = 2u << 12;  // GPLL0 的一半，300 MHz，不分频，再乘以 M/N

enum : unsigned {
  forceDefault = 0x20, engineState = 0x40, outputControl = 0x24, clockGating = 0x28, sendClock = 0x48, receiveClock = 0x4c, firmwareRevision = 0x68, clockSelect = 0x7c,
  byteGranularity = 0x254, dmaMode = 0x258, sendFormat = 0x25c, txPacking0 = 0x260, txPacking1 = 0x264, sendBits = 0x268, stopBits = 0x26c,
  sendLength = 0x270, receiveFormat = 0x280, rxPacking0 = 0x284, rxPacking1 = 0x288, receiveBits = 0x28c, idleBits = 0x294, sendParity = 0x2a4,
  receiveParity = 0x2a8, flowControl = 0x2ac, sendCommand = 0x600, sendControl = 0x604, sendStatus = 0x610, sendStatusEnable = 0x614, sendStatusClear = 0x618,
  receiveCommand = 0x630, receiveControl = 0x634, receiveStatus = 0x640, receiveStatusEnable = 0x644, receiveStatusClear = 0x648,
  receiveLevel = 0x810, holdLevel = 0x814, eventEnable = 0xe18, interruptEnable = 0xe1c, depths = 0xe28, dmaConfig = 0xe30,
};
constexpr unsigned dmaTx = 0xc30, dmaRx = 0xd30;                 // 发送和接收各有一组同样的寄存器
enum : unsigned { dmaLow = 0, dmaHigh = 4, dmaAttribute = 8, dmaLength = 0xc, dmaStatus = 0x10, dmaClear = 0x14, dmaEnable = 0x1c, dmaReceived = 0x24, dmaReset = 0x28 };
constexpr uint32_t protocolSerial = 2, startCommand = 1u << 27, manageFlow = 1u << 7, cancelCommand = 1u << 2, cancelDone = 1u << 4;
constexpr uint32_t abortCommand = 1u << 1, abortDone = 1u << 5, sendActive = 1u << 0, receiveActive = 1u << 12;
constexpr uint32_t dmaDone = 1u << 0, dmaEnd = 1u << 1, dmaBusError = 1u << 2, dmaResetDone = 1u << 3;
constexpr unsigned rxOffset = 4096;                              // 缓冲区前半发送，后半接收
}  // namespace

bool SerialPort::setClock(uint32_t numerator, uint32_t denominator) {
  clocks.write(sourceM, numerator);
  clocks.write(sourceN, ~(denominator - numerator) & 0xffff);
  clocks.write(sourceD, ~denominator & 0xffff);
  clocks.write(sourceConfig, fromPll | fractional);
  clocks.write(sourceCommand, clocks.read(sourceCommand) | 1);
  for (int i = 0; i < 500 && (clocks.read(sourceCommand) & 1); i++) IODelay(1);
  if (clocks.read(sourceCommand) & 1) { LOG("clock source did not change: %08x %08x", clocks.read(sourceCommand), clocks.read(sourceConfig)); return false; }
  return true;
}

bool SerialPort::start() {
  if (!gts7l_serial_group_open() || !clocks.adopt(mapPhysical(clocksBase, 0x1000, 0))) return false;
  gts7l_clock_vote(1u << clockVote);
  for (int i = 0; i < 200 && (clocks.read(clockStatus) & clockOff); i++) IODelay(5);
  if (clocks.read(clockStatus) & clockOff) { LOG("engine clock did not start (%08x)", clocks.read(clockStatus)); return false; }

  Registers group;
  if (!group.adopt(mapPhysical(groupBase, 0x1000)) || !engine.adopt(mapPhysical(engineBase, 0x4000, 0))) return false;
  const uint32_t version = group.read(4), revision = engine.read(firmwareRevision);
  group.release();
  samples = version >= 0x20050000 ? 16 : 32;
  LOG("engine version %08x firmware %08x depths %08x source %08x", version, revision, engine.read(depths), clocks.read(sourceConfig));
  if ((revision >> 8 & 0xff) != protocolSerial) { LOG("engine is not configured as a serial port"); return false; }

  buffer = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits>(kIOMapWriteCombineCache), 8192, 8192);
  IOByteCount length = 0;
  physical = buffer ? buffer->getPhysicalSegment(0, &length) : 0;
  if (!physical || length < 8192) { LOG("no memory for the serial port"); return false; }
  bytes = static_cast<uint8_t *>(buffer->getBytesNoCopy());

  // CTS、RTS、TX、RX。空闲时 TX 是高电平
  constexpr struct { unsigned pin; uint32_t mode; } lines[] = {{16, 1u << 2}, {17, 1u << 2 | 1}, {18, 1u << 2 | 3}, {19, 1u << 2}};
  for (auto line : lines) {
    Registers pin;
    if (!pin.adopt(mapPhysical(pins + 0x1000 * line.pin, 0x1000, 0))) return false;
    pin.write(0, line.mode);
    pin.release();
  }

  engine.write(eventEnable, 0);
  engine.write(interruptEnable, 0);
  engine.write(sendStatusClear, ~0u);
  engine.write(receiveStatusClear, ~0u);
  engine.write(clockGating, engine.read(clockGating) | 0x7f);
  engine.write(dmaConfig, engine.read(dmaConfig) | 0xf);
  engine.write(outputControl, 0x7f);
  engine.write(forceDefault, 1);
  engine.write(dmaMode, 1);
  engine.write(sendStatusEnable, ~0u);
  engine.write(receiveStatusEnable, ~0u);
  // 每 4 字节一个字，低位先发
  engine.write(txPacking0, 0x4380e); engine.write(txPacking1, 0xc3e0e);
  engine.write(rxPacking0, 0x4380e); engine.write(rxPacking1, 0xc3e0e);
  engine.write(byteGranularity, 0);
  engine.write(sendFormat, 0); engine.write(sendParity, 0); engine.write(sendBits, 8); engine.write(stopBits, 0);
  engine.write(receiveFormat, 0); engine.write(receiveParity, 0); engine.write(receiveBits, 8);
  engine.write(idleBits, 160);                                   // 空闲这么多位以后，把已经收到的交出来
  const uint32_t depth = engine.read(depths) >> 16 & 0x3f;
  engine.write(receiveLevel, 2);
  engine.write(holdLevel, depth > 4 ? depth - 2 : 14);           // 队列快满时让对方暂停
  return true;
}

void SerialPort::waitForBytes() {
  const uint64_t at = physical + rxOffset;
  engine.write(dmaRx + dmaClear, ~0u);
  engine.write(dmaRx + dmaEnable, dmaDone | dmaEnd | dmaBusError);
  engine.write(dmaRx + dmaLow, static_cast<uint32_t>(at));
  engine.write(dmaRx + dmaHigh, static_cast<uint32_t>(at >> 32));
  engine.write(dmaRx + dmaAttribute, 0);
  engine.write(dmaRx + dmaLength, batch);
  listening = true;
}

// 还没有把缓冲区交给 DMA 时，它写不到我们的内存，不必确认
bool SerialPort::stopReceiving() {
  if (stop(true)) listening = false;
  return !listening;
}

bool SerialPort::setSpeed(uint32_t baud) {
  const bool fast = baud > 115200;
  if (!stopReceiving()) { deaf = true; return false; }
  // 115200 × 16 × 4 = 7.3728 MHz；3200000 × 16 = 51.2 MHz
  if (fast ? !setClock(samples == 16 ? 64 : 128, 375) : !setClock(384, 15625)) return false;
  const uint32_t divider = (fast ? 1 : 64 / samples) << 4 | 1;
  engine.write(clockSelect, 0);
  engine.write(sendClock, divider);
  engine.write(receiveClock, divider);
  engine.write(receiveCommand, startCommand | manageFlow);
  waitForBytes();
  return true;
}

void SerialPort::hold(bool stop) { engine.write(flowControl, stop ? 1u << 31 | 1u << 1 : 0); }

bool SerialPort::waitFor(unsigned offset, uint32_t bit) {
  for (int i = 0; i < 2000 && !(engine.read(offset) & bit); i++) IODelay(10);
  return engine.read(offset) & bit;
}

// 让正在进行的发送或接收停下来，确认引擎和 DMA 都空闲以后才返回 true。先取消，不行再中止，然后复位这一边的 DMA：
// 次序和期限来自 Linux 的 qcom_geni_serial_stop_tx_dma、qcom_geni_serial_stop_rx_dma 和 geni_i2c_tx_fsm_rst，本机的 Gts7lTouch/I2cBus.cpp 也是这样
bool SerialPort::stop(bool receiving) {
  const unsigned control = receiving ? receiveControl : sendControl, status = receiving ? receiveStatus : sendStatus;
  const unsigned clear = receiving ? receiveStatusClear : sendStatusClear, dma = receiving ? dmaRx : dmaTx;
  const uint32_t active = receiving ? receiveActive : sendActive;
  if (engine.read(engineState) & active) {
    engine.write(clear, ~0u);
    engine.write(control, cancelCommand);
    waitFor(status, cancelDone);
    if (engine.read(engineState) & active) {
      engine.write(control, abortCommand);
      waitFor(status, abortDone);
    }
  }
  engine.write(dma + dmaClear, ~0u);
  engine.write(dma + dmaReset, 1);
  const bool reset = waitFor(dma + dmaStatus, dmaResetDone);
  const bool idle = reset && !(engine.read(engineState) & active);
  if (!idle) logState(receiving ? "the receiver did not stop" : "the sender did not stop");
  engine.write(dma + dmaClear, ~0u);
  engine.write(clear, ~0u);
  return idle;
}

bool SerialPort::recover() {
  if (inFlight) { stuck = !stop(false); if (!stuck) inFlight = 0; }
  if (deaf) deaf = !stopReceiving();
  return !failed();
}

bool SerialPort::begin(const uint8_t *data, unsigned length) {
  if (failed() || inFlight || !length || length > batch) return false;
  memcpy(bytes, data, length);
  barrier();
  engine.write(sendStatusClear, ~0u);
  engine.write(dmaTx + dmaClear, ~0u);
  engine.write(sendLength, length);
  engine.write(sendCommand, startCommand);
  engine.write(dmaTx + dmaEnable, dmaDone | dmaBusError);
  engine.write(dmaTx + dmaLow, static_cast<uint32_t>(physical));
  engine.write(dmaTx + dmaHigh, static_cast<uint32_t>(physical >> 32));
  engine.write(dmaTx + dmaAttribute, 1);
  engine.write(dmaTx + dmaLength, length);
  // 115200 时每字节 87 微秒；对方也可能让我们等一会儿
  clock_interval_to_deadline(500, kMillisecondScale, &deadline);
  inFlight = length;
  return true;
}

bool SerialPort::sending() {
  if (stuck || !inFlight) return false;
  const bool refused = engine.read(dmaTx + dmaStatus) & dmaBusError;
  sent = !refused && (engine.read(sendStatus) & 1);
  if (!sent && !refused && mach_absolute_time() <= deadline) return true;
  if (sent) { inFlight = 0; return false; }
  // 引擎还在读缓冲区，不能接着放下一个包。这里就让它停下，免得一直占着总线
  stuck = true;
  logState("send");
  const bool stopped = stop(false);
  LOG("a packet of %u bytes was not sent: %s, the sender %s", inFlight, refused ? "bus error" : "timeout", stopped ? "stopped" : "is still busy");
  return false;
}

bool SerialPort::send(const uint8_t *data, unsigned length) {
  if (!begin(data, length)) return false;
  while (sending()) if (length > 64) IOSleep(1); else IODelay(20);
  return sent;
}

unsigned SerialPort::receive(uint8_t *data) {
  if (deaf) return 0;
  const uint32_t state = engine.read(dmaRx + dmaStatus);
  if (!(state & (dmaDone | dmaEnd | dmaBusError))) return 0;
  if (state & dmaBusError) {
    // 这一批的内容和长度都不可信。丢掉以后接不上原来的包，所以不在这里重新开始接收，见 failed
    deaf = true;
    logState("receive");
    const bool stopped = stopReceiving();
    LOG("a batch was dropped: bus error, the receiver %s", stopped ? "stopped" : "is still busy");
    return 0;
  }
  unsigned length = engine.read(dmaRx + dmaReceived) & 0xffffff;
  if (length > batch) length = batch;
  barrier();
  memcpy(data, bytes + rxOffset, length);
  waitForBytes();
  return length;
}

void SerialPort::logState(const char *when) {
  LOG("%s: state %08x, tx %08x dma %08x, rx %08x dma %08x length %u, lines %08x, clock %08x", when, engine.read(engineState), engine.read(sendStatus), engine.read(dmaTx + dmaStatus),
      engine.read(receiveStatus), engine.read(dmaRx + dmaStatus), engine.read(dmaRx + dmaReceived), engine.read(0x908), clocks.read(clockStatus));
}
