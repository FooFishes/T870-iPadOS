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
constexpr uint16_t eitherHalf = 0x400;
stream_claim claims[] = {{0x800, true, false, false}, {0x840, true, false, false}, {0x801, false, false, false}, {0x841, false, false, false}};

Registers lite, phy;
SmmuBank bank;
IOBufferMemoryDescriptor *tableMemory;                 // 建好之后一直留着：bank 启用以后硬件随时会读它
bool bankReady, mapped;
unsigned bankFailures;
struct Placed { uint16_t stream, mask; unsigned entry; bool away; } placed[8];           // 登记成功的各项，最多每个编号两项。away：上次看到它指向别处
unsigned placedCount;
bool live;                                             // 接收端的时钟开着，可以访问它的寄存器
bool resting = true;                                   // 写内存的部分确认停着。只有复位得到确认或者断过电才能变回真，见 receiver_rest

uint32_t csid(unsigned offset) { return lite.read(decoder + offset); }
void csid(unsigned offset, uint32_t value) { lite.write(decoder + offset, value); }

template <typename Test> bool until(Test test, unsigned microseconds) {
  for (unsigned i = 0; i < microseconds / 10; i++) { if (test()) return true; IODelay(10); }
  return test();
}

// ---- 内存映射 ----

void remember(uint16_t stream, uint16_t mask, unsigned entry) {
  if (placedCount < sizeof(placed) / sizeof(*placed)) placed[placedCount++] = {stream, mask, entry, false};
}

// context 指向一个 bool：登记表里留下了弄不清的内容，这一次不再写任何一项
bool registerOne(void *context, uint16_t stream, uint16_t mask, int attempts) {
  bool &stuck = *static_cast<bool *>(context);
  if (stuck) return false;
  const uint32_t match = gpu_smr(stream, mask);
  // 已经有一项和我们要写的完全相同，用的也是我们的表：那就是以前写的，接着用。再加一项的话，同一个编号会匹配到两项
  int mine = -1;
  for (unsigned i = 0; i < bank.entries; i++) {
    if (!gpu_smr_overlaps(bank.smr[i], stream, mask)) continue;
    if (mine < 0 && entry_look(bank.smr[i], bank.s2cr[i], match, gpu_s2cr(bank.number)) == ENTRY_OURS) { mine = static_cast<int>(i); continue; }
    LOG("SMMU stream %x/%x already used by entry %u: %08x %08x", stream, mask, i, bank.smr[i], bank.s2cr[i]);
    return false;
  }
  if (mine >= 0) {
    LOG("SMMU entry %d: stream %x/%x -> bank %u is there already", mine, stream, mask, bank.number);
    remember(stream, mask, static_cast<unsigned>(mine));
    return true;
  }
  int tried = 0;
  for (int entry = static_cast<int>(bank.entries) - 1; entry >= 0 && tried < attempts; entry--) {
    if (bank.smr[entry] & (GPU_SMR_VALID | 0x7fff)) continue;
    tried++;
    const bool accepted = bank.attach(static_cast<unsigned>(entry), match);
    LOG("SMMU entry %d: stream %x/%x -> bank %u %s", entry, stream, mask, bank.number, accepted ? "accepted" : "refused");
    if (accepted) {
      bank.smr[entry] = match;
      bank.s2cr[entry] = gpu_s2cr(bank.number);
      remember(stream, mask, static_cast<unsigned>(entry));
      return true;
    }
    // 被拒绝后要恢复成原样。没有恢复时按实际内容记下来，免得以后把它当成空的。编号没有恢复时还要马上停下：
    // 它可能已经启用，再用另一项登记同样的编号，硬件就会匹配到两项。只有目标没有恢复时，这一项没有启用，不影响别的
    const uint32_t nowMatch = bank.smmu.read(smmuMatch + 4 * static_cast<unsigned>(entry)), nowTarget = bank.smmu.read(smmuTarget + 4 * static_cast<unsigned>(entry));
    if (nowMatch != bank.smr[entry] || nowTarget != bank.s2cr[entry]) {
      LOG("SMMU entry %d NOT restored: %08x %08x instead of %08x %08x", entry, nowMatch, nowTarget, bank.smr[entry], bank.s2cr[entry]);
      stuck = nowMatch != bank.smr[entry];
      bank.smr[entry] = nowMatch;
      bank.s2cr[entry] = nowTarget;
      if (stuck) return false;
    }
  }
  return false;
}
// SMMU 记下的上一次没有匹配任何登记的访问，编号在最后一个数的低 15 位。cr0 的第 10 位为 0 时，这样的访问会不经映射直接通过
void logUnmatched(const char *when) {
  LOG("%s: SMMU cr0 %08x, unmatched access %08x at %08x%08x, details %08x %08x", when, bank.smmu.read(0x00), bank.smmu.read(0x48), bank.smmu.read(0x44), bank.smmu.read(0x40),
      bank.smmu.read(0x50), bank.smmu.read(0x54));
}

// 这个 SMMU 由大家共用，登记和映射表的寄存器可能在相机关着的时候被改掉。只凭上次成功过就开始写，画面可能不经映射落到别处。
// 所以每次打开都和刚读到的内容对照。编号已经不是我们的，才从记录里划掉，再补上；编号还是我们的、只是指向别处，就一直记着，每次再看：
// 划掉的话，它恢复之后会被当成别人的，相机就再也打不开。返回是否一项也没有少，away 是指向别处的有几项
bool stillPlaced(unsigned *away) {
  const unsigned before = placedCount;
  for (unsigned i = 0; i < placedCount;) {
    const Placed p = placed[i];
    const entry_state state = entry_look(bank.smr[p.entry], bank.s2cr[p.entry], gpu_smr(p.stream, p.mask), gpu_s2cr(bank.number));
    if (state != ENTRY_GONE) {
      const bool elsewhere = state == ENTRY_AWAY;
      if (elsewhere != p.away) LOG("SMMU entry %u for stream %x/%x %s: %08x %08x", p.entry, p.stream, p.mask, elsewhere ? "points ELSEWHERE, not starting" : "is ours again",
                                   bank.smr[p.entry], bank.s2cr[p.entry]);
      placed[i++].away = elsewhere;
      *away += elsewhere;
      continue;
    }
    LOG("SMMU entry %u for stream %x/%x is LOST: %08x %08x", p.entry, p.stream, p.mask, bank.smr[p.entry], bank.s2cr[p.entry]);
    claim_lost(claims, sizeof(claims) / sizeof(*claims), eitherHalf, p.stream, p.mask);
    placed[i] = placed[--placedCount];
  }
  return placedCount == before;
}
// 这个 bank 还是我们写的那张表，并且开着。只读
bool stillOurs() {
  ArmSmmu4KProgramResult seen = {};
  const ArmSmmu4KStatus status = ArmSmmu4KObserveOwnedContext(&bank.io, bank.number, &bank.context, &seen);
  if (status == ArmSmmu4KSuccess || status == ArmSmmu4KFault) return true;               // 有没清掉的错误时，内容也已经核对过
  LOG("SMMU bank %u is LOST: status %d, sctlr %08x tcr %08x ttbr %llx", bank.number, status, seen.readback.sctlr, seen.readback.tcr, seen.readback.ttbr0);
  return false;
}

// 相机要用的每个编号是不是正好匹配一项，而且那一项用的是我们的表。写过的几项都对还不够：别人可能在相机关着的时候又加了一项
bool confirmed(bool missing) {
  uint16_t bad = 0;
  if (streams_ours(bank.smr, bank.s2cr, bank.entries, claims, sizeof(claims) / sizeof(*claims), eitherHalf, gpu_s2cr(bank.number), missing, &bad)) return true;
  LOG("SMMU stream %x does NOT lead only to bank %u, not starting", bad, bank.number);
  for (unsigned i = 0; i < bank.entries; i++) if (gpu_smr_overlaps(bank.smr[i], bad, 0)) LOG("SMMU entry %u matches it: %08x %08x", i, bank.smr[i], bank.s2cr[i]);
  return false;
}

// 分两步：启用映射表；登记使用它的设备编号。登记可能只成功一部分，下次只补剩下的（v146 接受过分开的 0x840 和 0xc40）。
// 开始之前不管有没有改过，都按整张表确认一次；不能确认时什么也不改，相机不能用，下次打开再看
bool openBank(const ArmSmmu4KConfig *config, const ArmSmmu4KResult *tables) {
  if (!bank.readTable()) return false;
  unsigned away = 0;
  const bool whole = stillPlaced(&away);
  const mapping now = {bankReady && stillOurs(), mapped && whole, placedCount, away, bankFailures};
  const mapping_step step = mapping_decide(&now);
  if (step == MAPPING_READY) return confirmed(false);
  if (step == MAPPING_REFUSE) return false;
  if (step == MAPPING_PROGRAM) {
    bankReady = bank.program(config, tables, firstBank, addressSpaceId);
    const ArmSmmu4KProgramResult &r = bank.result;
    LOG("SMMU bank %u: status %d phase %u, sctlr %08x tcr %08x ttbr %llx", bank.number, bank.status, r.phase, r.readback.sctlr, r.readback.tcr, r.readback.ttbr0);
    if (!bankReady) { bankFailures++; return false; }
  }
  if (!confirmed(true)) return false;
  logUnmatched("before");
  bool stuck = false;
  if (!claim_streams(claims, sizeof(claims) / sizeof(*claims), eitherHalf, registerOne, &stuck) || stuck) return false;
  return bank.readTable() && confirmed(false);
}

// 允许接收端写内存之前的最后一次核对，三样在同一处看：登记表、我们的映射表、有没有错误。打开时已经核对过登记，但是配置传感器用了一些时间，
// 断流以后重新开始时更久。旧的错误刚刚清掉，接收端也刚复位，这时又有错误，说明还有别的访问在用这张表
bool readyToWrite() {
  gts7l_smmu_lock();
  const bool streams = bank.readTable() && confirmed(false), ours = stillOurs();
  const uint32_t fault = bank.fault() & SmmuBank::faultBits;
  gts7l_smmu_unlock();
  if (fault) LOG("SMMU bank %u has a NEW fault %08x at %llx, not starting", bank.number, fault, bank.faultAddress());
  return streams && ours && !fault;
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

// 把缓冲区的地址写成映射表。失败时不留下任何东西：这时硬件还不知道这张表
static bool buildTables(IOBufferMemoryDescriptor *const *buffers, unsigned count, ArmSmmu4KConfig *config, ArmSmmu4KResult *result) {
  size_t most = 0, ranges = 0;
  for (unsigned i = 0; i < count; i++) {
    if (buffers[i]->getLength() > addressStep) return false;
    most += buffers[i]->getLength() / PAGE_SIZE;
  }
  auto *list = static_cast<ArmSmmu4KRange *>(IOMallocZeroData(most * sizeof(ArmSmmu4KRange)));
  bool ok = list;
  for (unsigned i = 0; ok && i < count; i++)
    for (IOByteCount at = 0, length = 0; ok && at < buffers[i]->getLength(); at += length) {
      const uint64_t physical = buffers[i]->getPhysicalSegment(at, &length, kIOMemoryMapperNone);
      ok = physical && length && ranges < most;
      if (!ok) break;
      length = min(length, buffers[i]->getLength() - at);
      // 与显示控制器一样不经过处理器的缓存，读取之前由 SensorCamera 清理缓存
      list[ranges++] = {firstAddress + i * addressStep + at, physical, length, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    }
  auto *memory = ok ? IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) | kIOMapWriteCombineCache, tableBytes, PAGE_SIZE) : nullptr;
  IOByteCount length = 0;
  const uint64_t tables = memory ? memory->getPhysicalSegment(0, &length) : 0;
  ok = tables && length >= tableBytes;
  if (ok) {
    *config = {32, 36, tables, count * addressStep / 4096};
    auto *words = static_cast<uint64_t *>(memory->getBytesNoCopy());
    for (uint32_t i = 0; i < tableBytes / 8; i++) const_cast<volatile uint64_t *>(words)[i] = 0;
    const ArmSmmu4KStatus status = ArmSmmu4KBuild(config, list, ranges, words, tableBytes / 4096, result);
    barrier();
    LOG("%u buffers in %zu pieces, tables status %d, %zu tables", count, ranges, status, result->table_pages);
    ok = status == ArmSmmu4KSuccess;
  } else LOG("no memory for the address tables");
  if (list) IOFreeData(list, most * sizeof(ArmSmmu4KRange));
  if (ok) tableMemory = memory; else OSSafeReleaseNULL(memory);
  return ok;
}

bool receiver_memory(IOBufferMemoryDescriptor *const *buffers, unsigned count) {
  static ArmSmmu4KConfig config;                       // bank 一直引用这两个
  static ArmSmmu4KResult result;
  static const IOBufferMemoryDescriptor *first;
  if (!tableMemory && !buildTables(buffers, count, &config, &result)) return false;
  if (!first) first = buffers[0];
  if (first != buffers[0]) { LOG("other buffers than the mapped ones, NOT used"); return false; }
  gts7l_smmu_lock();
  mapped = openBank(&config, &result);
  gts7l_smmu_unlock();
  if (!mapped) LOG("the camera cannot reach memory: bank %s, streams %d%d %d%d %d%d %d%d", bankReady ? "ready" : "NOT ready", claims[0].lower, claims[0].upper,
                   claims[1].lower, claims[1].upper, claims[2].lower, claims[2].upper, claims[3].lower, claims[3].upper);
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
  if (!resetWriter() || !resetDecoder() || !readyToWrite()) return false;
  resting = false;
  startWriter(in, first, second);
  startDecoder(in);
  if (!in.generator) startPhy(in);
  return true;
}

bool receiver_stop(const ReceiverInput &in, unsigned frameMs) {
  if (live && lite.base) {
    csid(streamControl, 0);
    csid(generatorControl, 0);
    // 先清掉以前的完成信号，再等正在写的一帧。传感器已经停在两帧之间时不会再有信号，所以最多等一帧
    receiver_frame_done();
    for (unsigned ms = 0; ms < frameMs && !receiver_frame_done(); ms++) IOSleep(1);
    csid(streamConfig0, 0);
    lite.write(writerConfig, 0);
    lite.write(liteUpdate, 1);
    if (resetWriter()) resting = true;
  }
  if (phy.base) { if (live) { phy.write(0x814, 0); phy.write(0x818, 0); } phy.release(); }
  live = false;
  receiver_clocks(in.phy, false);
  return resting;
}

bool receiver_rest(unsigned phyNumber) {
  if (resting) return true;
  if (receiver_clocks(phyNumber, true) && lite.base) resting = resetWriter();
  receiver_clocks(phyNumber, false);
  LOG("the receiver did not confirm its last stop, reset again: %s", resting ? "confirmed" : "still NOT confirmed");
  return resting;
}

void receiver_unpowered() { resting = true; }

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
