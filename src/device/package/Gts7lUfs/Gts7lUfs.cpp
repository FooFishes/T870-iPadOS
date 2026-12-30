// SM-T870 的 UFS 存储驱动。整个逻辑单元只读，唯一可写的是名为 ipados-data 的分区。
//
// 沿用引导程序留下的链路：不碰 PHY、时钟和复位，只记录它们的状态，状态不对就放弃。
// 会写的控制器寄存器只有中断使能（清零）、请求队列的地址和开关、门铃，以及读取链路参数用的 UIC 寄存器。
// 另外会关闭 UFS 自己的两个 SMMU 上下文的地址转换（如果开着）。
// 所有请求都经过 UfsCore.c 的 ufs_guard()，它只放行读取，以及整个落在数据分区里的写入。
//
// 启动参数 gts7l-ufs：
//   0 或没有   不接触硬件
//   1          检查状态、识别逻辑单元、读取 GPT，写入日志，不向系统提供磁盘
//   2          同上，并把 gts7l-ufs-lun（默认 0）发布为只读磁盘
//
// 设备树的 /chosen 里有 gts7l-root-policy 时（见 RootPolicy.h），iPadOS 系统分区的每一块在交给系统之前都要通过校验，
// 其他分区一律不可读。这时如果还有 ipados-data 分区，它会作为另一块可写的磁盘发布，用作 /private/var
// （挂载见补丁 data-volume.patch）。内核通过文件末尾的 native_verified_block_* 函数确认根卷来自这样的分区。
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/IOBSD.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/OSKextLib.h>
#include <libkern/crypto/sha2.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include "../Common/Registers.h"
#include "RootPolicy.h"
#include "UfsCore.h"

#define LOG(format, ...) IOLog("Gts7lUfs: " format "\n", ##__VA_ARGS__)

namespace {
// SM8250 的 GCC 和 apps SMMU，偏移来自 Linux 的 gcc-sm8250.c 和 sm8250.dtsi
constexpr uint64_t gccPage = 0x177000, smmuGlobal0 = 0x15000000, smmuSize = 0x100000;
constexpr unsigned gdscUfs = 0x04, axiClock = 0x10, ahbClock = 0x18, uniproClock = 0x5c, aggreClock = 0xcc;
// UFS 控制器和它的内联加密引擎各用一个 stream
constexpr uint16_t streams[] = {0x0e0, 0x4e0};
constexpr unsigned transferSize = UFS_MAX_TRANSFER;
// 真机的闪存最多等 2 秒。QEMU 的磁盘在电脑忙的时候会停顿几秒，等不到就停用驱动会让整次测试作废
constexpr unsigned commandTimeoutMs = 2000, emulatorTimeoutMs = 60000;

void sha256(const void *bytes, size_t length, uint8_t digest[ROOT_DIGEST]) {
  SHA256_CTX context;
  SHA256_Init(&context);
  SHA256_Update(&context, bytes, length);
  SHA256_Final(digest, &context);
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
  unsigned commandTimeout = commandTimeoutMs;
  volatile bool closing = false;  // 即将重启，控制器只留给 writeLast
  struct ufs_capacity dataCapacity = {};

  // 系统分区的校验。lba 是逻辑单元里的块号
  struct Verified {
    struct root_volume volume;
    uint64_t lba;                 // 分区开头
    uint64_t hashes;              // 摘要分区开头
    uint32_t partition;           // GPT 里的序号，从 1 开始
    IOBufferMemoryDescriptor *directory;
  } verified[ROOT_VOLUMES_MAX] = {};
  unsigned verifiedCount = 0;
  bool restricted = false;        // 只允许读分区表和受校验的分区
  uint8_t verifiedLun = 0;
  struct ufs_window dataWindow = {}; // ipados-data 分区，blocks 为 0 表示没有
  uint64_t tableEnd = 0;          // 开头的分区表之后的第一块
  static constexpr unsigned leafSlots = 512, leafBatch = 8;
  IOBufferMemoryDescriptor *snapshot = nullptr, *leaves = nullptr;
  uint32_t leafTags[leafSlots] = {}; // 卷号和页号加一，0 表示空

  bool adoptFirmwareState(bool sm8250);
  bool openStreams();
  IOBufferMemoryDescriptor *allocate(unsigned size, uint64_t *physical);
  bool startQueue();
  void logLink();
  enum ufs_status ring(struct ufs_result *result);
  enum ufs_status run(const struct ufs_command *c, uint8_t lun, struct ufs_result *result);
  void failed(const char *what, enum ufs_status status, const struct ufs_result &r);
  void readPartitions(uint8_t lun, const struct ufs_capacity &capacity);
  bool preparePolicy(uint8_t lun, const struct ufs_capacity &capacity, const struct ufs_gpt &gpt, const uint8_t *table);
  IOReturn readRaw(uint8_t lun, const struct ufs_capacity &capacity, uint64_t lba, uint32_t blocks);
  const uint8_t *leafPage(unsigned index, uint32_t page, const struct ufs_capacity &capacity);
  bool verifyRange(const struct ufs_capacity &capacity, uint64_t lba, uint32_t blocks);
  bool identify(uint8_t lun, struct ufs_capacity *capacity, struct ufs_identity *identity);
  bool publish(uint8_t lun, const struct ufs_capacity &capacity, const struct ufs_identity &identity, bool dataDisk);

public:
  bool start(IOService *provider) override;
  void free() override;
  // 读入 blocks 个块并复制到 buffer 的 offset 处
  IOReturn readBlocks(uint8_t lun, const struct ufs_capacity &capacity, uint64_t lba, uint32_t blocks,
                      IOMemoryDescriptor *buffer, uint64_t offset);
  // 数据分区的读写，block 从分区开头算起
  IOReturn transferData(const struct ufs_capacity &capacity, uint64_t block, uint32_t blocks,
                        IOMemoryDescriptor *buffer, uint64_t offset, bool write);
  IOReturn synchronizeData();
  // 读数据分区的一块，block 从分区开头算起
  bool readDataBlock(uint64_t block, void *bytes);
  // 重启前的最后一次写入：panic 时也能用，不睡眠、不加锁、不分配内存。blocks 是每一块的位置
  bool writeLast(const uint64_t *blocks, unsigned count, void (*fill)(uint8_t *bytes, size_t length));
  bool isOnline() const { return online; }
  // 第 partition 个分区受校验时返回对应的记录
  const struct root_volume *verifiedVolume(uint32_t partition) const {
    for (unsigned i = 0; i < verifiedCount; i++) if (verified[i].partition == partition) return &verified[i].volume;
    return nullptr;
  }
};
OSDefineMetaClassAndStructors(Gts7lUfsController, IOService)
static Gts7lUfsController *dataController; // 发布了数据分区的控制器

// ---- 磁盘 ----

class Gts7lUfsDisk : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(Gts7lUfsDisk)
  Gts7lUfsController *controller = nullptr;
  struct ufs_capacity capacity = {};
  struct ufs_identity identity = {};
  uint8_t lun = 0;
  uint64_t blocks = 0;            // 磁盘的大小；数据盘只有分区那么大
  bool dataDisk = false;
public:
  bool configure(Gts7lUfsController *owner, uint8_t unit, const struct ufs_capacity &c, const struct ufs_identity &id, uint64_t dataBlocks) {
    if (!init(nullptr)) return false;
    controller = owner; lun = unit; capacity = c; identity = id;
    dataDisk = dataBlocks != 0;
    blocks = dataDisk ? dataBlocks : c.blocks;
    return true;
  }
  bool isDataDisk() const { return dataDisk; }
  // 数据盘上的内容没有校验，绝不能当作系统卷
  const struct root_volume *verifiedVolume(uint32_t partition) const { return dataDisk ? nullptr : controller->verifiedVolume(partition); }
  IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnNotWritable; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return identity.vendor; }
  char *getProductString() override { return identity.product; }
  char *getRevisionString() override { return identity.revision; }
  char *getAdditionalDeviceInfoString() override { return const_cast<char *>(dataDisk ? "UFS, iPadOS data" : "UFS, read-only"); }
  IOReturn reportBlockSize(UInt64 *value) override { *value = capacity.block_size; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = blocks - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override {
    *present = controller->isOnline();
    if (changed) *changed = false;
    return kIOReturnSuccess;
  }
  IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = !dataDisk; return kIOReturnSuccess; }
  IOReturn getWriteCacheState(bool *value) override { *value = dataDisk; return kIOReturnSuccess; }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
  IOReturn doSynchronizeCache() override { return dataDisk ? controller->synchronizeData() : kIOReturnSuccess; }
  IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
  IOReturn doUnmap(IOBlockStorageDeviceExtent *, UInt32, IOOptionBits) override { return kIOReturnNotWritable; }
  IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                            IOStorageAttributes *, IOStorageCompletion *completion) override;
};
OSDefineMetaClassAndStructors(Gts7lUfsDisk, IOBlockStorageDevice)

IOReturn Gts7lUfsDisk::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                        IOStorageAttributes *, IOStorageCompletion *completion) {
  if (!buffer) return kIOReturnBadArgument;
  bool write = buffer->getDirection() == kIODirectionOut;
  if (!write && buffer->getDirection() != kIODirectionIn) return kIOReturnBadArgument;
  if (write && !dataDisk) return kIOReturnNotWritable;
  if (!completion || !completion->action || !count || block >= blocks || count > blocks - block ||
      buffer->getLength() < count * capacity.block_size) return kIOReturnBadArgument;
  const uint32_t step = transferSize / capacity.block_size;
  uint64_t done = 0;
  IOReturn status = kIOReturnSuccess;
  while (done < count && status == kIOReturnSuccess) {
    uint32_t part = static_cast<uint32_t>(count - done < step ? count - done : step);
    status = dataDisk ? controller->transferData(capacity, block + done, part, buffer, done * capacity.block_size, write)
                      : controller->readBlocks(lun, capacity, block + done, part, buffer, done * capacity.block_size);
    if (status == kIOReturnSuccess) done += part;
  }
  completion->action(completion->target, completion->parameter, status, done * capacity.block_size);
  return kIOReturnSuccess;
}

// ---- 接管 ----

bool Gts7lUfsController::adoptFirmwareState(bool sm8250) {
  struct ufs_snapshot s = {};
  if (!sm8250) commandTimeout = emulatorTimeoutMs;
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
  if (!online || !ufs_guard(page, commandPhysical, &dataWindow)) return UFS_HOST_ERROR;
  host.write(UFS_REG_IS, host.read(UFS_REG_IS));
  barrier();
  host.write(UFS_REG_UTRLDBR, 1);
  uint64_t deadline, now = mach_absolute_time(), poll;
  clock_interval_to_deadline(commandTimeout, kMillisecondScale, &deadline);
  clock_interval_to_deadline(500, kMicrosecondScale, &poll);
  while (host.read(UFS_REG_UTRLDBR) & 1) {
    if (host.read(UFS_REG_IS) & UFS_IS_FATAL) break;
    now = mach_absolute_time();
    if (now >= deadline) break;
    if (now < poll || closing) IODelay(2); else IOSleep(1);
  }
  barrier();
  uint32_t interrupts = host.read(UFS_REG_IS);
  if ((host.read(UFS_REG_UTRLDBR) & 1) || (interrupts & UFS_IS_FATAL)) {
    // 控制器可能还会访问缓冲区：停用驱动，并且不再释放这两块内存
    online = false;
    if (closing) return UFS_PENDING; // panic 时不能再写日志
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
  while (closing) IOSleep(1000); // 马上就要重启，停在这里比报错好
  enum ufs_status status = UFS_HOST_ERROR;
  for (unsigned attempt = 0; attempt < 4; attempt++) {
    if (!ufs_prepare(command->getBytesNoCopy(), commandPhysical, c, lun, dataPhysical, &dataWindow)) return UFS_HOST_ERROR;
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

// 读到 data 里。调用者持有 gate
IOReturn Gts7lUfsController::readRaw(uint8_t lun, const struct ufs_capacity &capacity, uint64_t lba, uint32_t blocks) {
  struct ufs_command c;
  struct ufs_result r = {};
  if (!ufs_cmd_read(&c, lba, blocks, capacity.block_size, capacity.blocks)) return kIOReturnBadArgument;
  enum ufs_status status = online ? run(&c, lun, &r) : UFS_HOST_ERROR;
  if (status == UFS_OK) return kIOReturnSuccess;
  if (online) failed("read", status, r);
  return kIOReturnIOError;
}

// 返回通过校验的叶页。会覆盖 data
const uint8_t *Gts7lUfsController::leafPage(unsigned index, uint32_t page, const struct ufs_capacity &capacity) {
  const Verified &v = verified[index];
  auto *cache = static_cast<uint8_t *>(leaves->getBytesNoCopy());
  auto *directory = static_cast<const uint8_t *>(v.directory->getBytesNoCopy());
  auto tag = [&](uint32_t p) { return (index << 24 | p) + 1; };
  auto slot = [&](uint32_t p) { return (p + index * leafSlots / 2) % leafSlots; };
  if (leafTags[slot(page)] != tag(page)) {
    uint32_t count = v.volume.leaf_pages - page < leafBatch ? v.volume.leaf_pages - page : leafBatch;
    if (readRaw(verifiedLun, capacity, v.hashes + v.volume.leaves + page, count) != kIOReturnSuccess) return nullptr;
    for (uint32_t i = 0; i < count; i++) {
      // 先复制再校验，之后只用这份副本
      uint32_t at = slot(page + i);
      leafTags[at] = 0;
      memcpy(cache + at * ROOT_BLOCK, static_cast<uint8_t *>(data->getBytesNoCopy()) + i * ROOT_BLOCK, ROOT_BLOCK);
      if (root_leaf_valid(&v.volume, directory, page + i, cache + at * ROOT_BLOCK, sha256)) leafTags[at] = tag(page + i);
    }
    if (leafTags[slot(page)] != tag(page)) {
      LOG("%s: hash page %u does not match", v.volume.partition, page);
      return nullptr;
    }
  }
  return cache + slot(page) * ROOT_BLOCK;
}

// 校验 snapshot 里从 lba 起的块。范围必须整个落在一个受校验的分区或开头的分区表里
bool Gts7lUfsController::verifyRange(const struct ufs_capacity &capacity, uint64_t lba, uint32_t blocks) {
  if (lba + blocks <= tableEnd) return true;
  for (unsigned index = 0; index < verifiedCount; index++) {
    const Verified &v = verified[index];
    if (lba < v.lba || lba + blocks > v.lba + v.volume.blocks) continue;
    for (uint32_t i = 0; i < blocks; i++) {
      uint64_t block = lba - v.lba + i;
      const uint8_t *leaf = leafPage(index, static_cast<uint32_t>(block / ROOT_FANOUT), capacity);
      if (!leaf) return false;
      if (!root_block_valid(&v.volume, leaf, block, static_cast<uint8_t *>(snapshot->getBytesNoCopy()) + i * ROOT_BLOCK, sha256)) {
        LOG("%s: block %llu does not match its hash", v.volume.partition, block);
        return false;
      }
    }
    return true;
  }
  return false;
}

IOReturn Gts7lUfsController::readBlocks(uint8_t lun, const struct ufs_capacity &capacity, uint64_t lba, uint32_t blocks,
                                        IOMemoryDescriptor *buffer, uint64_t offset) {
  IOByteCount length = static_cast<IOByteCount>(blocks) * capacity.block_size;
  IOLockLock(gate);
  IOReturn result = readRaw(lun, capacity, lba, blocks);
  if (result == kIOReturnSuccess) {
    const void *bytes = data->getBytesNoCopy();
    if (restricted) {
      // data 是设备可写的非缓存内存：先复制出来，校验和交付都用副本
      memcpy(snapshot->getBytesNoCopy(), bytes, length);
      bytes = snapshot->getBytesNoCopy();
      if (lun != verifiedLun || !verifyRange(capacity, lba, blocks)) result = kIOReturnNotPermitted;
    }
    if (result == kIOReturnSuccess && buffer->writeBytes(offset, bytes, length) != length) result = kIOReturnVMError;
  }
  IOLockUnlock(gate);
  return result;
}

IOReturn Gts7lUfsController::transferData(const struct ufs_capacity &capacity, uint64_t block, uint32_t blocks,
                                          IOMemoryDescriptor *buffer, uint64_t offset, bool write) {
  IOByteCount length = static_cast<IOByteCount>(blocks) * capacity.block_size;
  if (!blocks || block >= dataWindow.blocks || blocks > dataWindow.blocks - block || length > transferSize) return kIOReturnBadArgument;
  uint64_t lba = dataWindow.first + block;
  IOReturn result;
  IOLockLock(gate);
  if (write) {
    struct ufs_command c;
    struct ufs_result r = {};
    if (buffer->readBytes(offset, data->getBytesNoCopy(), length) != length) result = kIOReturnVMError;
    else if (!ufs_cmd_write(&c, lba, blocks, capacity.block_size, capacity.blocks)) result = kIOReturnBadArgument;
    else {
      barrier();
      enum ufs_status status = online ? run(&c, dataWindow.lun, &r) : UFS_HOST_ERROR;
      result = status == UFS_OK ? kIOReturnSuccess : kIOReturnIOError;
      if (status != UFS_OK) LOG("write of %u blocks at data block %llu failed", blocks, block);
      if (status != UFS_OK && online) failed("write", status, r);
    }
  } else {
    result = readRaw(dataWindow.lun, capacity, lba, blocks);
    if (result == kIOReturnSuccess && buffer->writeBytes(offset, data->getBytesNoCopy(), length) != length) result = kIOReturnVMError;
  }
  IOLockUnlock(gate);
  return result;
}

// 把设备自己的写缓存写入闪存。APFS 依靠它保证先后顺序，所以失败必须上报
IOReturn Gts7lUfsController::synchronizeData() {
  struct ufs_command c;
  struct ufs_result r = {};
  ufs_cmd_synchronize_cache(&c);
  IOLockLock(gate);
  enum ufs_status status = online ? run(&c, dataWindow.lun, &r) : UFS_HOST_ERROR;
  if (status != UFS_OK && online) failed("synchronize cache", status, r);
  IOLockUnlock(gate);
  return status == UFS_OK ? kIOReturnSuccess : kIOReturnIOError;
}

// 系统在磁盘上面建立了哪些对象：驱动、整盘、分区表、分区
bool Gts7lUfsController::readDataBlock(uint64_t block, void *bytes) {
  if (block >= dataWindow.blocks) return false;
  IOLockLock(gate);
  const bool done = readRaw(dataWindow.lun, dataCapacity, dataWindow.first + block, 1) == kIOReturnSuccess;
  if (done) memcpy(bytes, data->getBytesNoCopy(), dataCapacity.block_size);
  IOLockUnlock(gate);
  return done;
}

bool Gts7lUfsController::writeLast(const uint64_t *blocks, unsigned count, void (*fill)(uint8_t *bytes, size_t length)) {
  const uint32_t size = dataCapacity.block_size;
  if (closing || !online || !size || count > transferSize / size) return false;
  closing = true;
  barrier();
  // 其他线程可能刚填好请求还没有敲门铃，也可能有一个请求正在进行
  IODelay(1000);
  for (unsigned waited = 0; (host.read(UFS_REG_UTRLDBR) & 1) && waited < 500000; waited += 10) IODelay(10);
  if (host.read(UFS_REG_UTRLDBR) & 1) return false;
  fill(static_cast<uint8_t *>(data->getBytesNoCopy()), static_cast<size_t>(count) * size);
  barrier();
  struct ufs_command c;
  struct ufs_result r = {};
  bool done = true;
  auto send = [&](uint64_t physical) {
    for (unsigned attempt = 0; attempt < 3; attempt++) {
      if (!ufs_prepare(command->getBytesNoCopy(), commandPhysical, &c, dataWindow.lun, physical, &dataWindow)) return false;
      if (ring(&r) == UFS_OK) return true;
    }
    return false;
  };
  for (unsigned at = 0, length; at < count; at += length) {
    for (length = 1; at + length < count && blocks[at + length] == blocks[at] + length;) length++;
    if (blocks[at] + length > dataWindow.blocks || !ufs_cmd_write(&c, dataWindow.first + blocks[at], length, size, dataCapacity.blocks) ||
        !send(dataPhysical + static_cast<uint64_t>(at) * size)) done = false;
  }
  ufs_cmd_synchronize_cache(&c);
  return send(dataPhysical) && done;
}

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

// 以下三个函数在磁盘发布之前运行，还没有其他使用者
void Gts7lUfsController::readPartitions(uint8_t lun, const struct ufs_capacity &capacity) {
  struct ufs_gpt gpt;
  auto *bytes = static_cast<const uint8_t *>(data->getBytesNoCopy());
  if (readRaw(lun, capacity, 1, 1) != kIOReturnSuccess) return;
  if (!ufs_gpt_header(bytes, capacity.block_size, capacity.blocks, &gpt)) { LOG("lun %u: no valid GPT header", lun); return; }
  if (readRaw(lun, capacity, gpt.table_lba, gpt.table_blocks) != kIOReturnSuccess) return;
  size_t length = static_cast<size_t>(gpt.table_blocks) * capacity.block_size;
  if (!ufs_gpt_table_valid(&gpt, bytes, length)) { LOG("lun %u: GPT entry checksum mismatch", lun); return; }
  unsigned valid = 0, invalid = 0;
  for (uint32_t i = 0; i < gpt.entry_count; i++) {
    struct ufs_partition p;
    int kind = ufs_gpt_partition(&gpt, bytes, i, &p);
    if (kind > 0) { valid++; LOG("lun %u part %u: %s %llu-%llu", lun, i + 1, p.name, p.first, p.last); }
    if (kind < 0) invalid++;
  }
  LOG("lun %u: GPT valid, %u partitions, %u out of range", lun, valid, invalid);
  // 后面还会用 data 读别的内容，所以分区表要另存一份
  auto *table = IOBufferMemoryDescriptor::withCapacity(length, kIODirectionInOut);
  if (!table) return;
  memcpy(table->getBytesNoCopy(), bytes, length);
  if (!preparePolicy(lun, capacity, gpt, static_cast<uint8_t *>(table->getBytesNoCopy()))) {
    verifiedCount = 0;
    LOG("no verified system volumes");
  }
  table->release();
}

bool Gts7lUfsController::preparePolicy(uint8_t lun, const struct ufs_capacity &capacity, const struct ufs_gpt &gpt, const uint8_t *table) {
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  OSObject *property = chosen ? chosen->copyProperty("gts7l-root-policy") : nullptr;
  OSSafeReleaseNULL(chosen);
  auto *policy = OSDynamicCast(OSData, property);
  struct root_volume volumes[ROOT_VOLUMES_MAX];
  uint64_t needed = 0, hashes = 0;
  unsigned count = policy ? root_policy_parse(static_cast<const uint8_t *>(policy->getBytesNoCopy()), policy->getLength(), volumes, &needed) : 0;
  OSSafeReleaseNULL(property);
  if (!count || capacity.block_size != ROOT_BLOCK) return false;
  for (uint32_t i = 0; i < gpt.entry_count; i++) {
    struct ufs_partition p;
    if (ufs_gpt_partition(&gpt, table, i, &p) <= 0) continue;
    uint64_t size = p.last - p.first + 1;
    if (!strcmp(p.name, "ipados-hashes") && size >= needed) hashes = p.first;
    for (unsigned n = 0; n < count; n++)
      if (!strcmp(p.name, volumes[n].partition) && size >= volumes[n].blocks) { verified[n].lba = p.first; verified[n].partition = i + 1; }
  }
  if (!hashes) { LOG("no ipados-hashes partition"); return false; }
  snapshot = IOBufferMemoryDescriptor::withCapacity(transferSize, kIODirectionInOut);
  leaves = IOBufferMemoryDescriptor::withCapacity(leafSlots * ROOT_BLOCK, kIODirectionInOut);
  if (!snapshot || !leaves) return false;
  for (unsigned n = 0; n < count; n++) {
    Verified &v = verified[n];
    v.volume = volumes[n];
    v.hashes = hashes;
    if (!v.partition) { LOG("no %s partition", v.volume.partition); return false; }
    v.directory = IOBufferMemoryDescriptor::withCapacity(v.volume.directory_blocks * ROOT_BLOCK, kIODirectionInOut);
    if (!v.directory) return false;
    auto *directory = static_cast<uint8_t *>(v.directory->getBytesNoCopy());
    for (uint32_t done = 0; done < v.volume.directory_blocks;) {
      uint32_t blocks = v.volume.directory_blocks - done, step = transferSize / ROOT_BLOCK;
      if (blocks > step) blocks = step;
      if (readRaw(lun, capacity, hashes + v.volume.directory + done, blocks) != kIOReturnSuccess) return false;
      memcpy(directory + done * ROOT_BLOCK, data->getBytesNoCopy(), blocks * ROOT_BLOCK);
      done += blocks;
    }
    if (!root_directory_valid(&v.volume, directory, sha256)) { LOG("%s: hash directory does not match", v.volume.partition); return false; }
    LOG("%s: partition %u, %llu blocks will be verified", v.volume.partition, v.partition, v.volume.blocks);
  }
  // 名称和类型都要对上才当作数据分区。其他分区永远不可写
  static const uint8_t apfs[16] = {0xef, 0x57, 0x34, 0x7c, 0, 0, 0xaa, 0x11, 0xaa, 0x11, 0, 0x30, 0x65, 0x43, 0xec, 0xac};
  struct ufs_window found = {};
  unsigned matches = 0;
  for (uint32_t i = 0; i < gpt.entry_count; i++) {
    struct ufs_partition p;
    if (ufs_gpt_partition(&gpt, table, i, &p) <= 0 || strcmp(p.name, "ipados-data") || memcmp(p.type, apfs, 16)) continue;
    matches++;
    found = {p.first, p.last - p.first + 1, capacity.block_size, lun};
  }
  // 与其他任何分区重叠时不启用
  for (uint32_t i = 0; matches == 1 && i < gpt.entry_count; i++) {
    struct ufs_partition p;
    if (ufs_gpt_partition(&gpt, table, i, &p) <= 0 || p.first == found.first) continue;
    if (p.first < found.first + found.blocks && p.last >= found.first) { LOG("ipados-data overlaps partition %u", i + 1); matches = 0; }
  }
  if (matches == 1) { dataWindow = found; LOG("ipados-data: blocks %llu-%llu writable", found.first, found.first + found.blocks - 1); }
  else LOG("no usable ipados-data partition");
  verifiedLun = lun;
  verifiedCount = count;
  tableEnd = gpt.table_lba + gpt.table_blocks;
  return true;
}

bool Gts7lUfsController::publish(uint8_t lun, const struct ufs_capacity &capacity, const struct ufs_identity &identity, bool dataDisk) {
  // 父类在预链接的 IOStorageFamily 里，必须先启动它
  OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
  if (loaded != kOSReturnSuccess) { LOG("IOStorageFamily unavailable (%x)", loaded); return false; }
  auto *disk = OSTypeAlloc(Gts7lUfsDisk);
  if (!disk || !disk->configure(this, lun, capacity, identity, dataDisk ? dataWindow.blocks : 0) || !disk->attach(this)) {
    OSSafeReleaseNULL(disk);
    return false;
  }
  if (!disk->start(this)) { disk->detach(this); disk->release(); return false; }
  disk->registerService();
  if (dataDisk) LOG("ipados-data published as a writable disk");
  else LOG("lun %u published read-only", lun);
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

  // 磁盘一发布，系统马上就会来读，而这里的询问不经过 gate。所以全部询问完才发布
  bool found = false, published = false;
  struct ufs_capacity capacity;
  struct ufs_identity identity;
  for (uint8_t lun = 0; lun < 32 && online; lun++) {
    struct ufs_capacity size;
    struct ufs_identity name;
    if (!(present >> lun & 1) || !identify(lun, &size, &name) || lun != wanted) continue;
    readPartitions(lun, size);
    capacity = size; identity = name; found = true;
  }
  // 真机上只发布受校验的系统分区；Android 的分区不交给系统
  restricted = verifiedCount || sm8250;
  if (found && online && mode >= 2 && (verifiedCount || !restricted)) {
    if (dataWindow.blocks) dataCapacity = capacity;
    published = publish(wanted, capacity, identity, false);
    if (published && dataWindow.blocks && publish(wanted, capacity, identity, true)) { retain(); dataController = this; }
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
  OSSafeReleaseNULL(snapshot);
  OSSafeReleaseNULL(leaves);
  for (auto &v : verified) OSSafeReleaseNULL(v.directory);
  host.release();
  smmu.release();
  if (gate) { IOLockFree(gate); gate = nullptr; }
  IOService::free();
}

// 给 Gts7lPlatform/LastLog.cpp 使用
extern "C" bool gts7l_ufs_read_data_block(uint64_t block, void *bytes) { return dataController && dataController->readDataBlock(block, bytes); }
extern "C" bool gts7l_ufs_write_last(const uint64_t *blocks, unsigned count, void (*fill)(uint8_t *bytes, size_t length)) {
  return dataController && dataController->writeLast(blocks, count, fill);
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

// ---- 根卷确认 ----
// 内核补丁 offline-owner-* 约定的接口：某个 BSD 设备是不是来自受校验分区的指定 APFS 卷

namespace {
// 沿着 provider 向上走到我们的磁盘。途中最后一个带分区序号的对象，就是 GPT 里的那个分区
const struct root_volume *volumeOfMedia(IOService *media) {
  auto *uuid = OSDynamicCast(OSString, media->getProperty("UUID"));
  uint32_t partition = 0;
  for (IOService *p = media; uuid && p; p = p->getProvider()) {
    if (auto *disk = OSDynamicCast(Gts7lUfsDisk, p)) {
      const struct root_volume *v = disk->verifiedVolume(partition);
      char text[37];
      if (!v) return nullptr;
      root_uuid_text(v->uuid, text);
      return uuid->isEqualTo(text) ? v : nullptr;
    }
    if (auto *number = OSDynamicCast(OSNumber, p->getProperty("Partition ID"))) partition = number->unsigned32BitValue();
  }
  return nullptr;
}

bool deviceOfMedia(IOService *media, dev_t *device) {
  auto *major_ = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey));
  auto *minor_ = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
  if (!major_ || !minor_) return false;
  *device = makedev(major_->unsigned32BitValue(), minor_->unsigned32BitValue());
  return true;
}

// 找出满足 wanted 的唯一一个 IOMedia，返回时已 retain
template <typename Test> IOService *onlyMedia(Test wanted) {
  OSDictionary *matching = IOService::serviceMatching("IOMedia");
  OSIterator *all = matching ? IOService::getMatchingServices(matching) : nullptr;
  OSSafeReleaseNULL(matching);
  IOService *found = nullptr;
  bool unique = true;
  while (OSObject *object = all ? all->getNextObject() : nullptr) {
    auto *media = OSDynamicCast(IOService, object);
    if (!media || !wanted(media)) continue;
    if (found) unique = false;
    else { found = media; found->retain(); }
  }
  OSSafeReleaseNULL(all);
  if (!unique) OSSafeReleaseNULL(found);
  return found;
}
}

extern "C" {
int native_verified_block_manifest_sha384(dev_t, const char *, uint8_t[48]);
int native_verified_block_root_authorized(dev_t);
int native_verified_block_volume_device(const char *, dev_t *, char *, size_t);
}

extern "C" int native_verified_block_manifest_sha384(dev_t device, const char *uuid, uint8_t digest[48]) {
  IOService *media = onlyMedia([&](IOService *m) { dev_t d; return deviceOfMedia(m, &d) && d == device; });
  const struct root_volume *v = media ? volumeOfMedia(media) : nullptr;
  OSSafeReleaseNULL(media);
  char text[37];
  if (!v) return 0;
  root_uuid_text(v->uuid, text);
  if (uuid && strcmp(uuid, text)) return 0;
  if (digest) {
    SHA384_CTX context;
    SHA384_Init(&context);
    SHA384_Update(&context, v->uuid, sizeof(v->uuid));
    SHA384_Update(&context, &v->blocks, sizeof(v->blocks));
    SHA384_Update(&context, v->root, sizeof(v->root));
    SHA384_Final(digest, &context);
  }
  return 1;
}

extern "C" int native_verified_block_root_authorized(dev_t device) {
  return native_verified_block_manifest_sha384(device, nullptr, nullptr);
}

extern "C" int native_verified_block_volume_device(const char *uuid, dev_t *device, char *path, size_t size) {
  if (!uuid || !device || !path) return 0;
  IOService *media = onlyMedia([&](IOService *m) {
    auto *own = OSDynamicCast(OSString, m->getProperty("UUID"));
    return own && own->isEqualTo(uuid);
  });
  auto *name = media ? OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey)) : nullptr;
  bool usable = name && volumeOfMedia(media) && deviceOfMedia(media, device) &&
                static_cast<size_t>(snprintf(path, size, "/dev/%s", name->getCStringNoCopy())) < size;
  OSSafeReleaseNULL(media);
  return usable;
}

// ---- 数据卷 ----
// 供补丁 data-volume.patch 使用：找到数据盘上的 APFS 卷。返回 0 表示找到，ENODEV 表示没有数据盘，ENXIO 表示等不到卷

extern "C" int gts7l_data_device(dev_t *device, char *path, size_t size) {
  auto onDataDisk = [](IOService *media) {
    for (IOService *p = media; p; p = p->getProvider())
      if (auto *disk = OSDynamicCast(Gts7lUfsDisk, p)) return disk->isDataDisk();
    return false;
  };
  IOService *whole = onlyMedia([&](IOService *m) { return onDataDisk(m) && OSDynamicCast(Gts7lUfsDisk, m->getProvider()->getProvider()); });
  if (!whole) return ENODEV;
  whole->release();
  for (unsigned attempt = 0; attempt < 100; attempt++) {
    // 卷的 UUID 由 src/system/make-data.py 固定
    IOService *media = onlyMedia([&](IOService *m) {
      auto *uuid = OSDynamicCast(OSString, m->getProperty("UUID"));
      return uuid && uuid->isEqualTo("7E870DA7-A000-4B1D-9C35-54375769F150") && onDataDisk(m);
    });
    auto *name = media ? OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey)) : nullptr;
    bool usable = name && deviceOfMedia(media, device) &&
                  static_cast<size_t>(snprintf(path, size, "/dev/%s", name->getCStringNoCopy())) < size;
    OSSafeReleaseNULL(media);
    if (usable) return 0;
    IOSleep(100);
  }
  return ENXIO;
}
