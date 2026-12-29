// SM-T870 的 UFS 只读存储驱动。
//
// 沿用引导程序留下的链路：不碰 PHY、时钟和复位，只记录它们的状态，状态不对就放弃。
// 会写的控制器寄存器只有中断使能（清零）、请求队列的地址和开关、门铃，以及读取链路参数用的 UIC 寄存器。
// 另外会关闭 UFS 自己的两个 SMMU 上下文的地址转换（如果开着）。
// 所有请求都经过 UfsCore.c 的 ufs_guard()，它只放行不改变介质的命令。
//
// 启动参数 gts7l-ufs：
//   0 或没有   不接触硬件
//   1          检查状态、识别逻辑单元、读取 GPT，写入日志，不向系统提供磁盘
//   2          同上，并把 gts7l-ufs-lun（默认 0）发布为只读磁盘
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>
#include "UfsCore.h"

#define LOG(format, ...) IOLog("Gts7lUfs: " format "\n", ##__VA_ARGS__)

namespace {
// SM8250 的 GCC 和 apps SMMU，偏移来自 Linux 的 gcc-sm8250.c 和 sm8250.dtsi
constexpr uint64_t gccPage = 0x177000, smmuGlobal0 = 0x15000000, smmuSize = 0x100000;
constexpr unsigned gdscUfs = 0x04, axiClock = 0x10, ahbClock = 0x18, uniproClock = 0x5c, aggreClock = 0xcc;
// UFS 控制器和它的内联加密引擎各用一个 stream
constexpr uint16_t streams[] = {0x0e0, 0x4e0};
constexpr unsigned transferSize = UFS_MAX_TRANSFER;
constexpr unsigned commandTimeoutMs = 2000;

inline void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }

struct Registers {
  IOMemoryMap *map = nullptr;
  volatile uint32_t *base = nullptr;
  bool adopt(IOMemoryMap *m) {
    map = m;
    base = m ? reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress()) : nullptr;
    return base != nullptr;
  }
  uint32_t read(unsigned offset) const { return base[offset / 4]; }
  void write(unsigned offset, uint32_t value) const { base[offset / 4] = value; barrier(); }
  void release() { OSSafeReleaseNULL(map); base = nullptr; }
};

IOMemoryMap *mapPhysical(uint64_t address, uint64_t size, IOOptionBits options = kIOMapReadOnly) {
  IODeviceMemory *memory = IODeviceMemory::withRange(address, size);
  if (!memory) return nullptr;
  IOMemoryMap *map = memory->map(kIOMapInhibitCache | options);
  memory->release();
  return map;
}

bool isCompatible(IOService *provider, const char *wanted) {
  OSData *data = OSDynamicCast(OSData, provider->getProperty("compatible"));
  if (!data) return false;
  auto *text = static_cast<const char *>(data->getBytesNoCopy());
  size_t length = data->getLength(), size = strlen(wanted) + 1;
  for (size_t at = 0; at + size <= length; at += strnlen(text + at, length - at) + 1)
    if (!memcmp(text + at, wanted, size)) return true;
  return false;
}
}

// ---- 控制器 ----

class Gts7lUfsController : public IOService {
  OSDeclareDefaultStructors(Gts7lUfsController)
  Registers host, smmu;
  uint32_t smmuBanks[2] = {}; // 两个 stream 的上下文，0 表示没有
  IOBufferMemoryDescriptor *command = nullptr, *data = nullptr;
  uint64_t commandPhysical = 0, dataPhysical = 0;
  IOLock *gate = nullptr;
  bool online = false;

  bool adoptFirmwareState(bool sm8250);
  bool openStreams();
  IOBufferMemoryDescriptor *allocate(unsigned size, uint64_t *physical);
  bool startQueue();
  void logLink();
  enum ufs_status ring(struct ufs_result *result);
  enum ufs_status run(const struct ufs_command *c, uint8_t lun, struct ufs_result *result);
  void failed(const char *what, enum ufs_status status, const struct ufs_result &r);
  void logPartitions(uint8_t lun, const struct ufs_capacity &capacity);
  bool identify(uint8_t lun, struct ufs_capacity *capacity, struct ufs_identity *identity);
  bool publish(uint8_t lun, const struct ufs_capacity &capacity, const struct ufs_identity &identity);

public:
  bool start(IOService *provider) override;
  void free() override;
  // 读入 blocks 个块并复制到 buffer 的 offset 处
  IOReturn readBlocks(uint8_t lun, const struct ufs_capacity &capacity, uint64_t lba, uint32_t blocks,
                      IOMemoryDescriptor *buffer, uint64_t offset);
  bool isOnline() const { return online; }
};
OSDefineMetaClassAndStructors(Gts7lUfsController, IOService)

// ---- 磁盘 ----

class Gts7lUfsDisk : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(Gts7lUfsDisk)
  Gts7lUfsController *controller = nullptr;
  struct ufs_capacity capacity = {};
  struct ufs_identity identity = {};
  uint8_t lun = 0;
public:
  bool configure(Gts7lUfsController *owner, uint8_t unit, const struct ufs_capacity &c, const struct ufs_identity &id) {
    if (!init(nullptr)) return false;
    controller = owner; lun = unit; capacity = c; identity = id;
    return true;
  }
  IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnNotWritable; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return identity.vendor; }
  char *getProductString() override { return identity.product; }
  char *getRevisionString() override { return identity.revision; }
  char *getAdditionalDeviceInfoString() override { return const_cast<char *>("UFS, read-only"); }
  IOReturn reportBlockSize(UInt64 *value) override { *value = capacity.block_size; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = capacity.blocks - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override {
    *present = controller->isOnline();
    if (changed) *changed = false;
    return kIOReturnSuccess;
  }
  IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = true; return kIOReturnSuccess; }
  IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
  // 从不写入，没有需要落盘的数据
  IOReturn doSynchronizeCache() override { return kIOReturnSuccess; }
  IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return kIOReturnSuccess; }
  IOReturn doUnmap(IOBlockStorageDeviceExtent *, UInt32, IOOptionBits) override { return kIOReturnNotWritable; }
  IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                            IOStorageAttributes *, IOStorageCompletion *completion) override;
};
OSDefineMetaClassAndStructors(Gts7lUfsDisk, IOBlockStorageDevice)

IOReturn Gts7lUfsDisk::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                        IOStorageAttributes *, IOStorageCompletion *completion) {
  if (!buffer) return kIOReturnBadArgument;
  if (buffer->getDirection() != kIODirectionIn) return kIOReturnNotWritable;
  if (!completion || !completion->action || !count || block >= capacity.blocks || count > capacity.blocks - block ||
      buffer->getLength() < count * capacity.block_size) return kIOReturnBadArgument;
  const uint32_t step = transferSize / capacity.block_size;
  uint64_t done = 0;
  IOReturn status = kIOReturnSuccess;
  while (done < count && status == kIOReturnSuccess) {
    uint32_t blocks = static_cast<uint32_t>(count - done < step ? count - done : step);
    status = controller->readBlocks(lun, capacity, block + done, blocks, buffer, done * capacity.block_size);
    if (status == kIOReturnSuccess) done += blocks;
  }
  completion->action(completion->target, completion->parameter, status, done * capacity.block_size);
  return kIOReturnSuccess;
}

// ---- 接管 ----

bool Gts7lUfsController::adoptFirmwareState(bool sm8250) {
  struct ufs_snapshot s = {};
  if (sm8250) {
    Registers gcc;
    if (!gcc.adopt(mapPhysical(gccPage, 0x1000))) { LOG("cannot map GCC"); return false; }
    s.has_gcc = true;
    s.gdsc = gcc.read(gdscUfs);
    s.ahb = gcc.read(ahbClock);
    s.axi = gcc.read(axiClock);
    s.aggre = gcc.read(aggreClock);
    s.unipro = gcc.read(uniproClock);
    gcc.release();
    LOG("GCC gdsc %08x ahb %08x axi %08x aggre %08x unipro %08x", s.gdsc, s.ahb, s.axi, s.aggre, s.unipro);
    enum ufs_verdict clocks = ufs_check_clocks(&s);
    if (clocks != UFS_ADOPT_OK) { LOG("not adopted: %s", ufs_verdict_name(clocks)); return false; }
  }
  s.cap = host.read(UFS_REG_CAP);
  s.version = host.read(UFS_REG_VER);
  s.hce = host.read(UFS_REG_HCE);
  s.hcs = host.read(UFS_REG_HCS);
  s.doorbell = host.read(UFS_REG_UTRLDBR);
  s.task_doorbell = host.read(UFS_REG_UTMRLDBR);
  LOG("host cap %08x ver %08x hce %08x hcs %08x doorbell %08x/%08x", s.cap, s.version, s.hce, s.hcs, s.doorbell, s.task_doorbell);
  LOG("host is %08x ie %08x ahit %08x list %08x%08x run %u errors %08x %08x %08x %08x %08x", host.read(UFS_REG_IS),
      host.read(UFS_REG_IE), host.read(UFS_REG_AHIT), host.read(UFS_REG_UTRLBAU), host.read(UFS_REG_UTRLBA),
      host.read(UFS_REG_UTRLRSR), host.read(UFS_REG_UECPA), host.read(UFS_REG_UECDL), host.read(UFS_REG_UECN),
      host.read(UFS_REG_UECT), host.read(UFS_REG_UECDME));
  enum ufs_verdict verdict = ufs_check_host(&s);
  if (verdict != UFS_ADOPT_OK) { LOG("not adopted: %s", ufs_verdict_name(verdict)); return false; }
  return true;
}

// DMA 使用物理地址，所以两个 stream 都要不经转换地通过 SMMU。
// 引导程序为它们各登记了一个上下文，三星内核和我们的固件都原样保留。
bool Gts7lUfsController::openStreams() {
  if (!smmu.adopt(mapPhysical(smmuGlobal0, smmuSize, 0))) { LOG("cannot map SMMU"); return false; }
  uint32_t scr0 = smmu.read(0), id1 = smmu.read(0x24), count = smmu.read(0x20) & 0xff, smr[128], s2cr[128];
  if (count > 128) count = 128;
  for (uint32_t i = 0; i < count; i++) { smr[i] = smmu.read(0x800 + 4 * i); s2cr[i] = smmu.read(0xc00 + 4 * i); }
  for (unsigned i = 0; i < 2; i++) {
    int matched;
    enum ufs_stream stream = ufs_smmu_stream(scr0, smr, s2cr, count, streams[i], &matched);
    LOG("SMMU scr0 %08x stream %03x entry %d: %s", scr0, streams[i], matched, ufs_stream_name(stream));
    if (stream == UFS_STREAM_BYPASS) continue;
    if (stream == UFS_STREAM_FAULT) return false;
    unsigned index = s2cr[matched] & 0xff;
    uint32_t bank = ufs_smmu_bank_offset(id1, index), type = smmu.read((id1 >> 31 ? 0x10000 : 0x1000) + 4 * index);
    if (index >= (id1 & 0xff) || bank + 0x1000 > smmuSize) return false;
    uint32_t control = smmu.read(bank);
    LOG("SMMU bank %u: cbar %08x sctlr %08x tcr %08x ttbr %08x%08x fsr %08x", index, type, control, smmu.read(bank + 0x30),
        smmu.read(bank + 0x24), smmu.read(bank + 0x20), smmu.read(bank + 0x58));
    if ((type >> 16 & 3) != 1) { LOG("not adopted: stage 2 is in use"); return false; }
    if (control & 1) {
      // 引导程序的页表只为它自己的缓冲区准备，所在内存也会被 XNU 覆盖。这个上下文只有 UFS 使用时才关闭转换
      if (!ufs_smmu_bank_exclusive(smr, s2cr, count, index)) { LOG("not adopted: bank is shared"); return false; }
      smmu.write(bank, control & ~1u);
      control = smmu.read(bank);
      LOG("SMMU bank %u: sctlr now %08x", index, control);
      if (control & 1) return false;
    }
    smmuBanks[i] = bank;
  }
  return true;
}

IOBufferMemoryDescriptor *Gts7lUfsController::allocate(unsigned size, uint64_t *physical) {
  // 控制器不与 CPU 缓存保持一致，所以用 Normal 非缓存映射，不需要手工清缓存
  auto *memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits>(kIOMapWriteCombineCache), size, UFS_PAGE_SIZE);
  if (!memory) return nullptr;
  IOByteCount length = 0;
  *physical = memory->getPhysicalSegment(0, &length);
  bool reachable = (host.read(UFS_REG_CAP) & UFS_CAP_64BIT) || *physical + size <= 1ull << 32;
  if (!*physical || length < size || !reachable) OSSafeReleaseNULL(memory);
  return memory;
}

bool Gts7lUfsController::startQueue() {
  command = allocate(UFS_PAGE_SIZE, &commandPhysical);
  data = allocate(transferSize, &dataPhysical);
  if (!command || !data) { LOG("no DMA memory"); return false; }
  bzero(command->getBytesNoCopy(), UFS_PAGE_SIZE);
  host.write(UFS_REG_IE, 0); // 用轮询，不使用中断
  host.write(UFS_REG_UTRLRSR, 0);
  host.write(UFS_REG_UTRLBA, static_cast<uint32_t>(commandPhysical));
  host.write(UFS_REG_UTRLBAU, static_cast<uint32_t>(commandPhysical >> 32));
  host.write(UFS_REG_UTRLRSR, 1);
  uint64_t actual = host.read(UFS_REG_UTRLBA) | static_cast<uint64_t>(host.read(UFS_REG_UTRLBAU)) << 32;
  if (actual != commandPhysical || !(host.read(UFS_REG_UTRLRSR) & 1)) {
    LOG("request list not accepted (%llx, expected %llx)", actual, commandPhysical);
    return false;
  }
  online = true;
  return true;
}

void Gts7lUfsController::logLink() {
  static const struct { uint16_t attribute; const char *name; } items[] = {
    {0x1571, "power mode"}, {0x1568, "tx gear"}, {0x1583, "rx gear"}, {0x156a, "hs rate"},
    {0x1561, "tx lanes"}, {0x1581, "rx lanes"},
  };
  for (auto &item : items) {
    if (!(host.read(UFS_REG_HCS) & UFS_HCS_UIC_READY)) { LOG("link: UIC not ready"); return; }
    host.write(UFS_REG_IS, UFS_IS_UIC_DONE);
    host.write(UFS_REG_UCMDARG1, static_cast<uint32_t>(item.attribute) << 16);
    host.write(UFS_REG_UCMDARG2, 0);
    host.write(UFS_REG_UCMDARG3, 0);
    host.write(UFS_REG_UICCMD, UFS_UIC_DME_GET);
    unsigned waited = 0;
    while (!(host.read(UFS_REG_IS) & UFS_IS_UIC_DONE) && waited++ < 5000) IODelay(10);
    if (waited > 5000) { LOG("link: %s timed out", item.name); return; }
    uint32_t error = host.read(UFS_REG_UCMDARG2) & 0xff, value = host.read(UFS_REG_UCMDARG3);
    host.write(UFS_REG_IS, UFS_IS_UIC_DONE);
    if (error) LOG("link: %s unavailable (%u)", item.name, error);
    else LOG("link: %s %u", item.name, value);
  }
}

// ---- 请求 ----

enum ufs_status Gts7lUfsController::ring(struct ufs_result *result) {
  auto *page = command->getBytesNoCopy();
  if (!online || !ufs_guard(page, commandPhysical)) return UFS_HOST_ERROR;
  host.write(UFS_REG_IS, host.read(UFS_REG_IS));
  barrier();
  host.write(UFS_REG_UTRLDBR, 1);
  uint64_t deadline, now = mach_absolute_time(), poll;
  clock_interval_to_deadline(commandTimeoutMs, kMillisecondScale, &deadline);
  clock_interval_to_deadline(500, kMicrosecondScale, &poll);
  while (host.read(UFS_REG_UTRLDBR) & 1) {
    if (host.read(UFS_REG_IS) & UFS_IS_FATAL) break;
    now = mach_absolute_time();
    if (now >= deadline) break;
    if (now < poll) IODelay(2); else IOSleep(1);
  }
  barrier();
  uint32_t interrupts = host.read(UFS_REG_IS);
  if ((host.read(UFS_REG_UTRLDBR) & 1) || (interrupts & UFS_IS_FATAL)) {
    // 控制器可能还会访问缓冲区：停用驱动，并且不再释放这两块内存
    online = false;
    LOG("controller stopped: doorbell %08x is %08x hcs %08x errors %08x %08x %08x %08x %08x", host.read(UFS_REG_UTRLDBR),
        interrupts, host.read(UFS_REG_HCS), host.read(UFS_REG_UECPA), host.read(UFS_REG_UECDL), host.read(UFS_REG_UECN),
        host.read(UFS_REG_UECT), host.read(UFS_REG_UECDME));
    if (smmu.base) LOG("SMMU global fault %08x %08x %08x", smmu.read(0x48), smmu.read(0x50), smmu.read(0x54));
    for (uint32_t bank : smmuBanks)
      if (bank) LOG("SMMU bank fault %08x at %08x%08x", smmu.read(bank + 0x58), smmu.read(bank + 0x64), smmu.read(bank + 0x60));
    host.write(UFS_REG_UTRLRSR, 0);
    ufs_decode(page, result);
    return UFS_PENDING;
  }
  return ufs_decode(page, result);
}

// 调用者持有 gate，或处于还没有其他使用者的启动阶段
enum ufs_status Gts7lUfsController::run(const struct ufs_command *c, uint8_t lun, struct ufs_result *result) {
  enum ufs_status status = UFS_HOST_ERROR;
  for (unsigned attempt = 0; attempt < 4; attempt++) {
    if (!ufs_prepare(command->getBytesNoCopy(), commandPhysical, c, lun, dataPhysical)) return UFS_HOST_ERROR;
    status = ring(result);
    if (status == UFS_BUSY_RETRY) IOSleep(10);
    else if (status != UFS_UNIT_ATTENTION) break;
  }
  return status;
}

void Gts7lUfsController::failed(const char *what, enum ufs_status status, const struct ufs_result &r) {
  LOG("%s: %s (ocs %x response %x scsi %x sense %x/%x/%x)", what, ufs_status_name(status), r.ocs, r.response,
      r.scsi_status, r.sense_key, r.asc, r.ascq);
}

IOReturn Gts7lUfsController::readBlocks(uint8_t lun, const struct ufs_capacity &capacity, uint64_t lba, uint32_t blocks,
                                        IOMemoryDescriptor *buffer, uint64_t offset) {
  struct ufs_command c;
  struct ufs_result r = {};
  if (!ufs_cmd_read(&c, lba, blocks, capacity.block_size, capacity.blocks)) return kIOReturnBadArgument;
  IOReturn result = kIOReturnSuccess;
  IOLockLock(gate);
  enum ufs_status status = online ? run(&c, lun, &r) : UFS_HOST_ERROR;
  if (status != UFS_OK) {
    if (online) failed("read", status, r);
    result = kIOReturnIOError;
  } else if (buffer && buffer->writeBytes(offset, data->getBytesNoCopy(), c.length) != c.length) {
    result = kIOReturnVMError;
  }
  IOLockUnlock(gate);
  return result;
}

// 系统在磁盘上面建立了哪些对象：驱动、整盘、分区表、分区
static void logClients(IOService *service, unsigned depth) {
  if (depth > 6) return;
  OSIterator *clients = service->getClientIterator();
  while (OSObject *object = clients ? clients->getNextObject() : nullptr) {
    auto *client = OSDynamicCast(IOService, object);
    if (!client) continue;
    auto *content = OSDynamicCast(OSString, client->getProperty("Content"));
    LOG("%*s%s %s %s%s", depth * 2, "", client->getMetaClass()->getClassName(), client->getName(),
        content ? content->getCStringNoCopy() : "",
        client->getProperty("Writable") == kOSBooleanTrue ? " WRITABLE" : "");
    logClients(client, depth + 1);
  }
  OSSafeReleaseNULL(clients);
}

static void logDisk(thread_call_param_t parameter, thread_call_param_t) {
  auto *disk = static_cast<IOService *>(parameter);
  logClients(disk, 0);
  disk->release();
}

// ---- 识别 ----

bool Gts7lUfsController::identify(uint8_t lun, struct ufs_capacity *capacity, struct ufs_identity *identity) {
  struct ufs_command c;
  struct ufs_result r = {};
  auto *bytes = static_cast<const uint8_t *>(data->getBytesNoCopy());
  ufs_cmd_inquiry(&c, 36);
  enum ufs_status status = run(&c, lun, &r);
  if (status != UFS_OK || !ufs_parse_inquiry(bytes, r.transferred, identity)) { failed("inquiry", status, r); return false; }
  ufs_cmd_test_unit_ready(&c);
  status = run(&c, lun, &r);
  if (status != UFS_OK) { failed("test unit ready", status, r); return false; }
  ufs_cmd_read_capacity(&c);
  status = run(&c, lun, &r);
  if ((status != UFS_OK && status != UFS_SHORT_READ) || !ufs_parse_capacity(bytes, r.transferred, capacity)) {
    failed("read capacity", status, r);
    return false;
  }
  LOG("lun %u: %s %s %s type %u, %llu blocks of %u", lun, identity->vendor, identity->product, identity->revision,
      identity->type, capacity->blocks, capacity->block_size);
  return true;
}

void Gts7lUfsController::logPartitions(uint8_t lun, const struct ufs_capacity &capacity) {
  struct ufs_gpt gpt;
  auto *bytes = static_cast<const uint8_t *>(data->getBytesNoCopy());
  if (readBlocks(lun, capacity, 1, 1, nullptr, 0) != kIOReturnSuccess) return;
  if (!ufs_gpt_header(bytes, capacity.block_size, capacity.blocks, &gpt)) { LOG("lun %u: no valid GPT header", lun); return; }
  if (readBlocks(lun, capacity, gpt.table_lba, gpt.table_blocks, nullptr, 0) != kIOReturnSuccess) return;
  if (!ufs_gpt_table_valid(&gpt, bytes, static_cast<size_t>(gpt.table_blocks) * capacity.block_size)) {
    LOG("lun %u: GPT entry checksum mismatch", lun);
    return;
  }
  unsigned valid = 0, invalid = 0;
  for (uint32_t i = 0; i < gpt.entry_count; i++) {
    struct ufs_partition p;
    int kind = ufs_gpt_partition(&gpt, bytes, i, &p);
    if (kind > 0) { valid++; LOG("lun %u part %u: %s %llu-%llu", lun, i + 1, p.name, p.first, p.last); }
    if (kind < 0) invalid++;
  }
  LOG("lun %u: GPT valid, %u partitions, %u out of range", lun, valid, invalid);
}

bool Gts7lUfsController::publish(uint8_t lun, const struct ufs_capacity &capacity, const struct ufs_identity &identity) {
  // 父类在预链接的 IOStorageFamily 里，必须先启动它
  OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
  if (loaded != kOSReturnSuccess) { LOG("IOStorageFamily unavailable (%x)", loaded); return false; }
  auto *disk = OSTypeAlloc(Gts7lUfsDisk);
  if (!disk || !disk->configure(this, lun, capacity, identity) || !disk->attach(this)) {
    OSSafeReleaseNULL(disk);
    return false;
  }
  if (!disk->start(this)) { disk->detach(this); disk->release(); return false; }
  disk->registerService();
  LOG("lun %u published read-only", lun);
  // 分区要等 bsd_init 继续之后才会出现，在这里等待只会拖慢启动，所以稍后再记录
  uint64_t deadline;
  clock_interval_to_deadline(10, kSecondScale, &deadline);
  thread_call_t later = thread_call_allocate(logDisk, disk);
  if (later) thread_call_enter_delayed(later, deadline); // disk 的引用由 logDisk 释放
  else disk->release();
  return true;
}

bool Gts7lUfsController::start(IOService *provider) {
  uint32_t mode = 0, wanted = 0;
  PE_parse_boot_argn("gts7l-ufs", &mode, sizeof(mode));
  PE_parse_boot_argn("gts7l-ufs-lun", &wanted, sizeof(wanted));
  if (!mode || !IOService::start(provider)) return false;
  bool sm8250 = isCompatible(provider, "qcom,sm8250-ufshc");
  if (!sm8250 && !isCompatible(provider, "jedec,ufs-2.0")) return false;
  gate = IOLockAlloc();
  if (!gate || provider->getResources() != kIOReturnSuccess ||
      !host.adopt(provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache)) || host.map->getLength() < 0x100) {
    LOG("cannot map the controller");
    return false;
  }
  LOG("mode %u, controller at %llx", mode, static_cast<uint64_t>(host.map->getPhysicalAddress()));
  if (!adoptFirmwareState(sm8250) || (sm8250 && !openStreams()) || !startQueue()) return false;
  logLink();

  struct ufs_result r = {};
  if (!ufs_prepare_nop(command->getBytesNoCopy(), commandPhysical)) return false;
  enum ufs_status status = ring(&r);
  if (status != UFS_OK) { failed("nop", status, r); return false; }
  LOG("device answers NOP");

  struct ufs_command c;
  uint32_t present = 0;
  ufs_cmd_report_luns(&c, 4096);
  status = run(&c, UFS_LUN_REPORT_LUNS, &r);
  int count = status == UFS_OK || status == UFS_SHORT_READ
    ? ufs_parse_luns(static_cast<const uint8_t *>(data->getBytesNoCopy()), r.transferred, &present) : -1;
  if (count < 0) { failed("report luns", status, r); return false; }
  LOG("%d logical units, bitmap %08x", count, present);

  bool published = false;
  for (uint8_t lun = 0; lun < 32 && online; lun++) {
    struct ufs_capacity capacity;
    struct ufs_identity identity;
    if (!(present >> lun & 1) || !identify(lun, &capacity, &identity)) continue;
    if (lun != wanted) continue;
    logPartitions(lun, capacity);
    if (mode >= 2 && online) published = publish(lun, capacity, identity);
  }
  LOG("done, %s", published ? "disk available" : online ? "no disk published" : "controller stopped");
  return true;
}

void Gts7lUfsController::free() {
  if (host.base && command) {
    // 只有队列确实停下后，才能交还控制器使用过的内存
    host.write(UFS_REG_UTRLRSR, 0);
    if (host.read(UFS_REG_UTRLDBR)) command = data = nullptr;
  }
  OSSafeReleaseNULL(command);
  OSSafeReleaseNULL(data);
  host.release();
  smmu.release();
  if (gate) { IOLockFree(gate); gate = nullptr; }
  IOService::free();
}

// 由 Gts7lPlatform 在 bsd_init 里调用
extern "C" void gts7l_ufs_start(void) {
  uint32_t mode = 0;
  if (!PE_parse_boot_argn("gts7l-ufs", &mode, sizeof(mode)) || !mode) return;
  OSDictionary *matching = IOService::nameMatching("ufshc");
  IOService *provider = matching ? IOService::waitForMatchingService(matching, 2 * NSEC_PER_SEC) : nullptr;
  OSSafeReleaseNULL(matching);
  if (!provider) { LOG("no ufshc node in the device tree"); return; }
  auto *controller = OSTypeAlloc(Gts7lUfsController);
  if (controller && controller->init() && controller->attach(provider)) {
    if (!controller->start(provider)) controller->detach(provider);
  }
  OSSafeReleaseNULL(controller);
  provider->release();
}
