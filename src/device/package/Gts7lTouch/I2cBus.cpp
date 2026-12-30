#include "I2cBus.h"
#include <IOKit/IOLib.h>
#include "../Gts7lUfs/UfsCore.h"

#define LOG(format, ...) IOLog("Gts7lI2c: " format "\n", ##__VA_ARGS__)

// Gts7lPlatform
extern "C" void gts7l_clock_vote(uint32_t bits);
extern "C" void gts7l_clock_vote_second(uint32_t bits);
extern "C" void gts7l_smmu_lock(void);
extern "C" void gts7l_smmu_unlock(void);

namespace {
// 地址写在这里而不在设备树里：上游生成系统用的设备树时，不接受 16 MiB 以下的寄存器地址
constexpr uint64_t gccCore = 0x123000;
struct Clock { const char *name; bool core; unsigned status, vote; };
// 每一组有自己的时钟页、总开关寄存器、SMMU stream 和引脚分区
struct Group { uint64_t clocks; void (*vote)(uint32_t); uint16_t stream; uint64_t pins; Clock shared[4]; };
constexpr uint64_t northPins = 0xf900000, southPins = 0xf500000;
const Group firstGroup = {0x117000, gts7l_clock_vote, 0x5a3, northPins,
  {{"core 2x", true, 0x008, 9}, {"core", true, 0x000, 8}, {"m-ahb", false, 0x004, 6}, {"s-ahb", false, 0x008, 7}}};
const Group lastGroup = {0x11e000, gts7l_clock_vote_second, 0x63, southPins,
  {{"core 2x", true, 0x278, 3}, {"core", true, 0x270, 0}, {"m-ahb", false, 0x004, 2}, {"s-ahb", false, 0x008, 1}}};
const Group &groupOf(unsigned number) { return number == 2 ? lastGroup : firstGroup; }
constexpr uint32_t clockOff = 1u << 31, clockHardwareGated = 1u << 1;

// 引脚控制器里每个引脚一页
enum PinRegister : unsigned { pinControl = 0, pinLevel = 4, pinInterruptConfig = 8, pinInterruptStatus = 12 };

constexpr uint64_t smmuBase = 0x15000000, smmuSize = 0x100000;

enum EngineRegister : unsigned {
  forceDefault = 0x20, outputControl = 0x24, clockGating = 0x28, serialClock = 0x48, fifoDisabled = 0x64, firmwareRevision = 0x68,
  clockSelect = 0x7c, byteGranularity = 0x254, dmaMode = 0x258, txPacking0 = 0x260, txPacking1 = 0x264, txLength = 0x26c, rxLength = 0x270,
  sclCounters = 0x278, rxPacking0 = 0x284, rxPacking1 = 0x288, command = 0x600, commandControl = 0x604, status = 0x610, statusEnable = 0x614,
  statusClear = 0x618, dmaTx = 0xc30, dmaRx = 0xd30, eventEnable = 0xe18, interruptEnable = 0xe1c, dmaConfig = 0xe30,
};
// 相对 dmaTx、dmaRx 的偏移
enum DmaRegister : unsigned { dmaLow = 0, dmaHigh = 4, dmaAttribute = 8, dmaLength = 0xc, dmaStatus = 0x10, dmaClear = 0x14, dmaEnable = 0x1c, dmaReset = 0x28 };

constexpr unsigned dmaSides[] = {dmaTx, dmaRx};
constexpr uint32_t protocolI2c = 3;
constexpr uint32_t commandDone = 1u << 0, cancelDone = 1u << 4, abortDone = 1u << 5;
constexpr uint32_t noAnswer = 1u << 10;
constexpr uint32_t errors = 1u << 1 | 1u << 2 | 1u << 3 | noAnswer | 1u << 12 | 1u << 13;   // 越界、非法、失败、无应答、协议错误、仲裁失败
constexpr uint32_t dmaDone = 1u << 0, dmaBusError = 1u << 2, dmaResetDone = 1u << 3;
constexpr unsigned rxOffset = 2048;                                                          // 缓冲区前半发送，后半接收
}  // namespace

// 打开整组公用的时钟，以及 own 指定的一个引擎的时钟
static bool openGroupClocks(const Group &group, const Clock *own) {
  Registers main, core;
  bool ok = main.adopt(mapPhysical(group.clocks, 0x1000)) && core.adopt(mapPhysical(gccCore, 0x1000));
  auto open = [&](const Clock &c) {
    if (!ok) return;
    uint32_t value = 0;
    group.vote(1u << c.vote);
    // 硬件自动开关的时钟空闲时显示为关闭，不用等
    for (int i = 0; i < 200 && ((value = (c.core ? core : main).read(c.status)) & clockOff) && !(value & clockHardwareGated); i++) IODelay(5);
    if ((value & clockOff) && !(value & clockHardwareGated)) { LOG("clock %s did not start (%08x)", c.name, value); ok = false; }
  };
  for (const Clock &c : group.shared) open(c);
  if (own) open(*own);
  main.release(); core.release();
  return ok;
}

bool I2cBus::openClocks() {
  Registers main;
  // 时钟源要是 19.2 MHz 的晶振，不分频；引导程序留下的就是这样
  const Group &group = groupOf(settings.group);
  if (!main.adopt(mapPhysical(group.clocks, 0x1000))) return false;
  const uint32_t source = main.read(settings.sourceConfig);
  main.release();
  if ((source & 0x71f) > 1) { LOG("unexpected clock source %08x", source); return false; }
  const Clock own = {"engine", false, settings.clockStatus, settings.clockVote};
  return openGroupClocks(group, &own);
}

// DMA 使用物理地址，引擎的 stream 要不经转换地通过 SMMU。没有登记的 stream 会被拒绝，
// 这时借用一个已经关闭转换的上下文（UFS 的）给它登记一项
static bool openStream(uint16_t engineStream) {
  Registers smmu;
  if (!smmu.adopt(mapPhysical(smmuBase, smmuSize, 0))) return false;
  uint32_t scr0 = smmu.read(0), id1 = smmu.read(0x24), count = smmu.read(0x20) & 0xff, smr[128], s2cr[128];
  if (count > 128) count = 128;
  int spare = -1, matched;
  for (uint32_t i = 0; i < count; i++) {
    smr[i] = smmu.read(0x800 + 4 * i);
    s2cr[i] = smmu.read(0xc00 + 4 * i);
    if (!(smr[i] >> 31)) spare = static_cast<int>(i);
    else LOG("SMMU entry %u: %08x -> %08x", i, smr[i], s2cr[i]);
  }
  auto bankOf = [&](uint32_t entry) { return ufs_smmu_bank_offset(id1, s2cr[entry] & 0xff); };
  enum ufs_stream stream = ufs_smmu_stream(scr0, smr, s2cr, count, engineStream, &matched);
  LOG("SMMU scr0 %08x stream %03x entry %d: %s", scr0, engineStream, matched, ufs_stream_name(stream));
  bool ok = stream == UFS_STREAM_BYPASS;
  if (stream == UFS_STREAM_TRANSLATED) {
    uint32_t bank = bankOf(matched), control = smmu.read(bank);
    if (control & 1 && ufs_smmu_bank_exclusive(smr, s2cr, count, s2cr[matched] & 0xff)) { smmu.write(bank, control & ~1u); control = smmu.read(bank); }
    LOG("SMMU bank %u: sctlr %08x", s2cr[matched] & 0xff, control);
    ok = !(control & 1);
  } else if (stream == UFS_STREAM_FAULT && matched < 0 && spare >= 0) {
    for (uint32_t i = 0; i < count && !ok; i++) {
      if (!(smr[i] >> 31) || (s2cr[i] >> 16 & 3) || bankOf(i) + 0x1000 > smmuSize || (smmu.read(bankOf(i)) & 1)) continue;
      uint32_t slot = 4 * static_cast<uint32_t>(spare);
      smmu.write(0xc00 + slot, s2cr[i]);
      smmu.write(0x800 + slot, 1u << 31 | engineStream);
      LOG("SMMU entry %d now %08x -> %08x (bank of entry %u)", spare, smmu.read(0x800 + slot), smmu.read(0xc00 + slot), i);
      ok = smmu.read(0x800 + slot) == (1u << 31 | engineStream) && (smmu.read(0xc00 + slot) & 0x300ff) == (s2cr[i] & 0x300ff);
      break;
    }
  }
  smmu.release();
  return ok;
}

bool I2cBus::configurePins() {
  for (unsigned pin : settings.pins) {
    Registers p;
    if (!p.adopt(mapPhysical(groupOf(settings.group).pins + 0x1000 * pin, 0x1000, 0))) return false;
    uint32_t before = p.read(pinControl);
    p.write(pinControl, 1u << 2);              // 功能 1（QUP），2 mA，板上有上拉
    LOG("pin %u: %08x -> %08x, level %u", pin, before, p.read(pinControl), p.read(pinLevel) & 1);
    p.release();
  }
  if (settings.interrupt < 0) return true;
  if (!interruptPin.adopt(mapPhysical(northPins + 0x1000 * static_cast<unsigned>(settings.interrupt), 0x1000, 0))) return false;
  interruptPin.write(pinControl, 0);           // 普通输入
  // 只让硬件记住下降沿（RAW_STATUS_EN），不向 CPU 发中断
  interruptPin.write(pinInterruptConfig, (interruptPin.read(pinInterruptConfig) & ~0x1fu) | 1u << 4 | 2u << 2 | 1u << 1);
  interruptPin.write(pinInterruptStatus, 0);
  return true;
}

// 供同一组里的蓝牙串口使用
extern "C" bool gts7l_serial_group_open(void) {
  gts7l_smmu_lock();
  const bool ok = openGroupClocks(firstGroup, nullptr) && openStream(firstGroup.stream);
  gts7l_smmu_unlock();
  return ok;
}

bool I2cBus::takeInterrupt() {
  if (!(interruptPin.read(pinInterruptStatus) & 1)) return false;
  interruptPin.write(pinInterruptStatus, 0);
  return true;
}

bool I2cBus::prepare() {
  if (!openClocks() || !engine.adopt(mapPhysical(settings.engine, 0x4000, 0))) return false;
  uint32_t revision = engine.read(firmwareRevision);
  LOG("engine %llx firmware %08x, register access %s", settings.engine, revision, engine.read(fifoDisabled) & 1 ? "disabled" : "available");
  if ((revision >> 8 & 0xff) != protocolI2c) { LOG("engine is not configured for I2C"); return false; }
  return openStream(groupOf(settings.group).stream) && configurePins();
}

bool I2cBus::start() {
  // 时钟和 SMMU 是各条总线共用的，两个线程同时登记会产生重复的 SMMU 项
  gts7l_smmu_lock();
  const bool prepared = prepare();
  gts7l_smmu_unlock();
  if (!prepared) return false;

  // 引擎不与 CPU 缓存保持一致，所以用非缓存映射
  buffer = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits>(kIOMapWriteCombineCache), 4096, 4096);
  if (!buffer) return false;
  IOByteCount length = 0;
  physical = buffer->getPhysicalSegment(0, &length);
  bytes = static_cast<uint8_t *>(buffer->getBytesNoCopy());
  if (!physical || length < 4096) return false;

  engine.write(eventEnable, 0);
  engine.write(interruptEnable, 0);
  engine.write(statusClear, ~0u);
  engine.write(clockGating, engine.read(clockGating) | 0x7f);
  engine.write(dmaConfig, engine.read(dmaConfig) | 0xf);
  engine.write(outputControl, 0x7f);
  engine.write(forceDefault, 1);
  engine.write(dmaMode, 1);
  engine.write(statusEnable, errors | commandDone | cancelDone | abortDone);
  // 每 4 字节一个字，高位先发
  engine.write(txPacking0, 0x7f8fe); engine.write(txPacking1, 0xffefe);
  engine.write(rxPacking0, 0x7f8fe); engine.write(rxPacking1, 0xffefe);
  engine.write(byteGranularity, 0);
  // 400 kHz
  engine.write(clockSelect, 0);
  engine.write(serialClock, 2u << 4 | 1);
  engine.write(sclCounters, 5u << 20 | 12u << 10 | 24);
  return true;
}

void I2cBus::recover() {
  engine.write(statusClear, ~0u);
  engine.write(commandControl, 1u << 2);       // 取消
  for (int i = 0; i < 100 && !(engine.read(status) & cancelDone); i++) IODelay(10);
  if (!(engine.read(status) & cancelDone)) {
    engine.write(commandControl, 1u << 1);     // 中止
    for (int i = 0; i < 100 && !(engine.read(status) & abortDone); i++) IODelay(10);
  }
  for (unsigned side : dmaSides) {
    engine.write(side + dmaReset, 1);
    for (int i = 0; i < 100 && !(engine.read(side + dmaStatus) & dmaResetDone); i++) IODelay(10);
    engine.write(side + dmaClear, ~0u);
  }
  engine.write(statusClear, ~0u);
}

// 数据在 bytes 里：发送从 0 开始，接收从 rxOffset 开始
bool I2cBus::message(uint8_t address, bool read, unsigned length, bool more) {
  unsigned side = read ? dmaRx : dmaTx;
  uint64_t at = physical + (read ? rxOffset : 0);
  engine.write(statusClear, ~0u);
  engine.write(side + dmaClear, ~0u);
  engine.write(read ? rxLength : txLength, length);
  engine.write(command, (read ? 2u : 1u) << 27 | static_cast<uint32_t>(address) << 9 | (more ? 1u << 2 : 0));
  engine.write(side + dmaEnable, dmaDone | dmaBusError);
  engine.write(side + dmaLow, static_cast<uint32_t>(at));
  engine.write(side + dmaHigh, static_cast<uint32_t>(at >> 32));
  engine.write(side + dmaAttribute, read ? 0 : 1);
  engine.write(side + dmaLength, length);

  if (length > 32) IOSleep(1);                 // 每字节约 23 微秒，长的传输不值得一直占着 CPU
  uint32_t state = 0, dma = 0;
  for (int i = 0; i < 2000; i++) {
    state = engine.read(status);
    dma = engine.read(side + dmaStatus);
    if ((state & errors) || (dma & dmaBusError)) break;
    if ((state & commandDone) && (dma & dmaDone)) {
      engine.write(statusClear, state);
      engine.write(side + dmaClear, dma);
      return true;
    }
    IODelay(10);
  }
  lastError = state | dma << 16;
  recover();
  return false;
}

bool I2cBus::transfer(uint8_t address, const uint8_t *out, unsigned outLength, uint8_t *in, unsigned inLength) {
  if (outLength > limit || inLength > limit || !outLength) return false;
  memcpy(bytes, out, outLength);
  barrier();
  if (!message(address, false, outLength, inLength != 0)) return false;
  if (!inLength) return true;
  return receive(address, in, inLength);
}

bool I2cBus::receive(uint8_t address, uint8_t *in, unsigned length) {
  if (!length || length > limit || !message(address, true, length, false)) return false;
  barrier();
  memcpy(in, bytes + rxOffset, length);
  return true;
}
