// 寄存器和顺序来自 Linux 的 camss-csiphy-3ph-1-0.c、camss-csid-gen2.c、camss-vfe-480.c（v6.12），地址与平板的设备树一致
#include "Receiver.h"
#include "../Common/SmmuBank.h"

namespace {
constexpr uint64_t phyBase = 0xac6a000, liteBase = 0xacd9000;
constexpr unsigned phySize = 0x2000, liteSize = 0x2200, decoder = 0x200;

enum LiteRegister : unsigned { liteVersion = 0x00, liteReset = 0x0c, liteUpdate = 0x20, liteCommand = 0x24, liteMask = 0x28, liteClear = 0x34, liteStatus = 0x40 };
enum BusRegister : unsigned { busGating = 0x1a08, busMask = 0x1a18, busClear = 0x1a20, busStatus = 0x1a28, busClearAll = 0x1a30, busTest = 0x1adc,
                              writerConfig = 0x1c00, writerAddress = 0x1c04, writerIncrement = 0x1c08, writerWidth = 0x1c0c, writerRow = 0x1c14, writerPacker = 0x1c18,
                              writerInterruptPeriod = 0x1c30, writerInterruptPattern = 0x1c34, writerDropPeriod = 0x1c38, writerDropPattern = 0x1c3c, writerBurst = 0x1c64 };
constexpr uint32_t liteResetEverything = 1u << 1, liteResetDone = 1u << 17, liteBusEvent = 1u << 4;
constexpr uint32_t writerUpdated = 1u << 0, writerDone = 1u << 4, writerOn = 1u << 0, writerRaw = 1u << 16;

enum DecoderRegister : unsigned { csidVersion = 0x00, csidReset = 0x10, receiverStatus = 0x20, receiverMask = 0x24, receiverClear = 0x28, streamStatus = 0x30,
                                  streamMask = 0x34, streamClear = 0x38, topStatus = 0x70, topMask = 0x74, topClear = 0x78, csidCommand = 0x80, receiverConfig0 = 0x100,
                                  receiverConfig1 = 0x104, streamConfig0 = 0x200, streamConfig1 = 0x204, streamControl = 0x208, dropPattern = 0x20c, dropPeriod = 0x210,
                                  subsamplePattern = 0x214, subsamplePeriod = 0x218, pixelPattern = 0x224, pixelPeriod = 0x228, linePattern = 0x22c, linePeriod = 0x230,
                                  generatorControl = 0x600, generatorChannel = 0x604, generatorBlanking = 0x608, generatorSeed = 0x60c, generatorSize = 0x610,
                                  generatorType = 0x614, generatorPayload = 0x618, generatorBars = 0x640, generatorBox = 0x644 };

// 相机硬件看到的地址。设备树允许 0x7400000 以上
constexpr uint64_t firstAddress = 0x10000000, addressStep = 0x2000000;
constexpr uint32_t tableBytes = 0x40000;
constexpr unsigned firstBank = 12, addressSpaceId = 0x1d;
// 设备树给 IFE 四个编号，各自连同加 0x400 的一个（掩码 0x400），没有写明 IFE-lite 用哪一个。
// 平板的固件只接受末位是 0 的两个（v145），另外两个各试一次。硬件用了没登记的编号时，receiver_log 会写出它是哪一个
constexpr uint16_t streams[] = {0x800, 0x840, 0x801, 0x841}, eitherHalf = 0x400;
constexpr unsigned neededStreams = 2;

Registers lite, phy;
SmmuBank bank;
IOBufferMemoryDescriptor *tableMemory;
bool mapped, live;                                     // live：接收端的时钟开着，可以访问它的寄存器

uint32_t csid(unsigned offset) { return lite.read(decoder + offset); }
void csid(unsigned offset, uint32_t value) { lite.write(decoder + offset, value); }

template <typename Test> bool until(Test test, unsigned microseconds) {
  for (unsigned i = 0; i < microseconds / 10; i++) { if (test()) return true; IODelay(10); }
  return test();
}

// ---- 内存映射 ----

bool registerOne(uint16_t stream, uint16_t mask, int attempts) {
  for (unsigned i = 0; i < bank.entries; i++)
    if (gpu_smr_overlaps(bank.smr[i], stream, mask)) { LOG("SMMU stream %x/%x already used by entry %u: %08x %08x", stream, mask, i, bank.smr[i], bank.s2cr[i]); return false; }
  int tried = 0;
  for (int entry = static_cast<int>(bank.entries) - 1; entry >= 0 && tried < attempts; entry--) {
    if (bank.smr[entry] & (GPU_SMR_VALID | 0x7fff)) continue;
    tried++;
    const uint32_t match = gpu_smr(stream, mask);
    const bool placed = bank.attach(static_cast<unsigned>(entry), match);
    LOG("SMMU entry %d: stream %x/%x -> bank %u %s", entry, stream, mask, bank.number, placed ? "accepted" : "refused");
    if (placed) { bank.smr[entry] = match; bank.s2cr[entry] = gpu_s2cr(bank.number); return true; }
  }
  return false;
}
bool registerStreams() {
  bool ok = true;
  for (unsigned i = 0; i < sizeof(streams) / sizeof(*streams); i++) {
    const bool needed = i < neededStreams;
    bool placed = registerOne(streams[i], eitherHalf, needed ? 4 : 1);
    // 合在一项里被拒绝时，两个编号分开登记（v146 接受过 0x840 和 0xc40）
    if (needed && !placed) {
      const bool lower = registerOne(streams[i], 0, 2), upper = registerOne(streams[i] | eitherHalf, 0, 2);
      placed = lower && upper;
    }
    if (needed) ok &= placed;
  }
  return ok;
}

// SMMU 记下的上一次没有匹配任何登记的访问，编号在最后一个数的低 15 位。cr0 的第 10 位为 0 时，这样的访问会不经映射直接通过
void logUnmatched(const char *when) {
  LOG("%s: SMMU cr0 %08x, unmatched access %08x at %08x%08x, details %08x %08x", when, bank.smmu.read(0x00), bank.smmu.read(0x48), bank.smmu.read(0x44), bank.smmu.read(0x40),
      bank.smmu.read(0x50), bank.smmu.read(0x54));
}

bool openBank(const ArmSmmu4KConfig *config, const ArmSmmu4KResult *tables) {
  if (!bank.readTable()) return false;
  const bool ready = bank.program(config, tables, firstBank, addressSpaceId);
  const ArmSmmu4KProgramResult &r = bank.result;
  LOG("SMMU bank %u: status %d phase %u, sctlr %08x tcr %08x ttbr %llx", bank.number, bank.status, r.phase, r.readback.sctlr, r.readback.tcr, r.readback.ttbr0);
  logUnmatched("before");
  return ready && registerStreams();
}

// ---- 各个部件 ----

void startPhy(const ReceiverInput &in) {
  // 每条线占一段寄存器，时钟线在 0x700；另有一段在 0x900 之后
  constexpr struct { uint16_t base, extra; } lanes[] = {{0x000, 0x900}, {0x700, 0xc80}, {0x200, 0xa00}, {0x400, 0xb00}, {0x600, 0xc00}};
  uint32_t enabled = 1u << 7;
  for (unsigned i = 0; i < in.lanes; i++) enabled |= 1u << 2 * i;
  phy.write(0x800, 1);
  IOSleep(5);
  phy.write(0x800, 0);
  phy.write(0x814, enabled);
  phy.write(0x818, 1);
  phy.write(0x81c, 2);
  phy.write(0x800, 0);
  for (const auto &lane : lanes) {
    const bool clock = lane.base == 0x700;
    auto set = [&](unsigned offset, uint32_t value) { phy.write(lane.base + offset, value); };
    set(0x30, 0);
    phy.write(lane.extra, 0x05);
    phy.write(lane.extra + 8, 0x10);
    phy.write(lane.extra + 4, 0x00);
    phy.write(lane.extra + 4, 0x07);
    set(0x04, 0x0c); set(0x2c, 0x01); set(0x34, 0x07); set(0x10, 0x02); set(0x1c, 0x08); set(0x3c, 0xb8);
    set(0x08, in.settle);
    set(0x00, clock ? 0x80 : 0x8d);
    if (clock) set(0x0c, 0xa5);
    set(0x38, clock ? 0x1f : 0xfe);
    set(0x14, 0x60);
    if (clock) set(0x28, 0x04);
    phy.write(0x800, 0x02);
    phy.write(0x884, 0x01);
  }
  for (unsigned i = 11; i < 22; i++) phy.write(0x800 + 4 * i, 0);        // 不用它的中断
}

bool resetDecoder() {
  csid(topClear, 1); csid(csidCommand, 1); csid(topMask, 1); csid(csidCommand, 1);
  csid(csidReset, 0x1e);
  const bool ok = until([] { return csid(topStatus) & 1; }, 20000);
  if (!ok) LOG("csid reset NOT confirmed: %08x", csid(topStatus));
  csid(topClear, 1); csid(csidCommand, 1);
  return ok;
}

void startGenerator(const ReceiverInput &in) {
  csid(generatorChannel, 1u << 10);
  csid(generatorBlanking, 0x740 | 0x3ff << 12);
  csid(generatorSeed, 0x12345678);
  csid(generatorSize, in.height | in.width << 16);
  csid(generatorType, CSI_RAW10);
  csid(generatorPayload, 0xbe << 4 | 2u << 16);                           // 逐字节递增，10 位
  csid(generatorBars, 0);
  csid(generatorBox, 0);
  csid(generatorControl, 1 | 1 << 1 | 1 << 2 | 3 << 4 | 0x64 << 8 | 0xa << 20);
}

void startDecoder(const ReceiverInput &in) {
  csid(receiverMask, ~0u);
  csid(streamMask, ~0u);
  if (in.generator) startGenerator(in);
  csid(streamConfig0, csid_stream(CSI_RAW10));
  csid(streamConfig1, 2);
  constexpr unsigned periods[] = {dropPeriod, subsamplePeriod, pixelPeriod, linePeriod}, patterns[] = {dropPattern, subsamplePattern, pixelPattern, linePattern};
  for (unsigned period : periods) csid(period, 1);
  for (unsigned pattern : patterns) csid(pattern, 0);
  csid(streamControl, 0);
  csid(streamConfig0, csid_stream(CSI_RAW10) | 1u << 31);
  csid(receiverConfig0, csid_receiver(in.generator ? 4 : in.lanes, in.generator ? 0 : in.phy));
  csid(receiverConfig1, 1 | 1 << 6);
  csid(streamControl, 1);                                                  // 从下一帧的开头开始
}

bool resetWriter() {
  lite.write(liteMask, liteResetDone);
  lite.write(liteReset, liteResetEverything);
  const bool ok = until([] { return lite.read(liteStatus) & liteResetDone; }, 20000);
  if (!ok) LOG("ife-lite reset NOT confirmed: %08x", lite.read(liteStatus));
  lite.write(liteClear, ~0u);
  lite.write(liteCommand, 1);
  return ok;
}

void startWriter(const ReceiverInput &in, int first, int second) {
  const uint32_t row = (in.width / 4 * 5 + 15) & ~15u;
  lite.write(liteMask, liteResetDone | liteBusEvent);
  lite.write(busMask, writerUpdated | writerDone);
  lite.write(busGating, 0x3ffffff);
  lite.write(busTest, 0);
  lite.write(writerIncrement, row * in.height);
  lite.write(writerBurst, 0xf);
  lite.write(writerWidth, 0xffff);
  lite.write(writerRow, row);
  lite.write(writerPacker, 0);
  lite.write(writerDropPeriod, 0);
  lite.write(writerDropPattern, 1);
  lite.write(writerInterruptPeriod, 0);
  lite.write(writerInterruptPattern, 1);
  lite.write(writerConfig, writerOn | writerRaw);
  receiver_queue(first);
  receiver_queue(second);
  lite.write(liteUpdate, 1);
}
}  // namespace

bool receiver_memory(IOBufferMemoryDescriptor *const *buffers, unsigned count) {
  static ArmSmmu4KConfig config;
  static ArmSmmu4KResult result;
  if (mapped) return true;
  size_t most = 0, ranges = 0;
  for (unsigned i = 0; i < count; i++) {
    if (buffers[i]->getLength() > addressStep) return false;
    most += buffers[i]->getLength() / PAGE_SIZE;
  }
  auto *list = static_cast<ArmSmmu4KRange *>(IOMallocZeroData(most * sizeof(ArmSmmu4KRange)));
  for (unsigned i = 0; list && i < count; i++)
    for (IOByteCount at = 0, length = 0; at < buffers[i]->getLength(); at += length) {
      const uint64_t physical = buffers[i]->getPhysicalSegment(at, &length, kIOMemoryMapperNone);
      if (!physical || !length || ranges == most) { IOFreeData(list, most * sizeof(ArmSmmu4KRange)); return false; }
      length = min(length, buffers[i]->getLength() - at);
      // 与显示控制器一样不经过处理器的缓存，读取之前由 SensorCamera 清理缓存
      list[ranges++] = {firstAddress + i * addressStep + at, physical, length, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    }
  tableMemory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) | kIOMapWriteCombineCache, tableBytes, PAGE_SIZE);
  IOByteCount length = 0;
  const uint64_t tables = tableMemory ? tableMemory->getPhysicalSegment(0, &length) : 0;
  bool ok = list && tables && length >= tableBytes;
  if (ok) {
    config = {32, 36, tables, count * addressStep / 4096};
    auto *words = static_cast<uint64_t *>(tableMemory->getBytesNoCopy());
    for (uint32_t i = 0; i < tableBytes / 8; i++) const_cast<volatile uint64_t *>(words)[i] = 0;
    const ArmSmmu4KStatus status = ArmSmmu4KBuild(&config, list, ranges, words, tableBytes / 4096, &result);
    barrier();
    LOG("%u buffers in %zu pieces, tables status %d, %zu tables", count, ranges, status, result.table_pages);
    ok = status == ArmSmmu4KSuccess;
  }
  if (list) IOFreeData(list, most * sizeof(ArmSmmu4KRange));
  if (!ok) return false;
  gts7l_smmu_lock();
  mapped = openBank(&config, &result);
  gts7l_smmu_unlock();
  return mapped;
}

void receiver_queue(int buffer) {
  if (live && buffer >= 0) lite.write(writerAddress, static_cast<uint32_t>(firstAddress + static_cast<unsigned>(buffer) * addressStep));
}

bool receiver_start(const ReceiverInput &in, int first, int second) {
  if (!mapped || !receiver_clocks(in.phy, true)) return false;
  live = true;
  if ((!lite.base && !lite.adopt(mapPhysical(liteBase, liteSize, 0))) || !phy.adopt(mapPhysical(phyBase + in.phy * phySize, phySize, 0))) return false;
  LOG("ife-lite version %08x, csid version %08x", lite.read(liteVersion), csid(csidVersion));
  bank.clearFault();
  if (!resetWriter() || !resetDecoder()) return false;
  startWriter(in, first, second);
  startDecoder(in);
  if (!in.generator) startPhy(in);
  return true;
}

void receiver_stop(const ReceiverInput &in) {
  if (live && lite.base) {
    csid(streamControl, 0);
    csid(generatorControl, 0);
    IOSleep(40);                                       // 让正在写的一帧结束
    csid(streamConfig0, 0);
    lite.write(writerConfig, 0);
    lite.write(liteUpdate, 1);
    resetWriter();
  }
  if (phy.base) { if (live) { phy.write(0x814, 0); phy.write(0x818, 0); } phy.release(); }
  live = false;
  receiver_clocks(in.phy, false);
}

bool receiver_frame_done() {
  if (!live) return false;
  const uint32_t seen = lite.read(busStatus);
  if (!seen) return false;
  lite.write(busClear, seen);
  lite.write(busClearAll, 1);
  lite.write(liteClear, liteBusEvent);
  lite.write(liteCommand, 1);
  return seen & writerDone;
}

void receiver_log(const char *when) {
  if (!live) return LOG("%s: the receiver is off", when);
  LOG("%s: csid receiver %08x stream %08x, ife %08x bus %08x, SMMU fault %08x at %llx reason %08x", when, csid(receiverStatus), csid(streamStatus), lite.read(liteStatus),
      lite.read(busStatus), bank.fault(), bank.faultAddress(), bank.faultReason());
  logUnmatched(when);
  csid(receiverClear, ~0u); csid(streamClear, ~0u); csid(csidCommand, 1);
}
