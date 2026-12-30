// SM-T870 的 UFS 存储驱动。整个逻辑单元只读，可写的只有 ipados-data 分区，以及 ipados-hashes 分区末尾留给重启记录的 64 块。
//
// 沿用引导程序留下的链路：不碰 PHY、时钟和复位，只记录它们的状态，状态不对就放弃。
// 会写的控制器寄存器只有中断使能（清零）、请求队列的地址和开关、门铃，以及读取链路参数用的 UIC 寄存器。
// 另外会关闭 UFS 自己的两个 SMMU 上下文的地址转换（如果开着）。
// 所有请求都经过 UfsCore.c 的 ufs_guard()，它只放行读取，以及整个落在可写范围里的写入。
//
// 请求在调用者的线程里执行，用一把锁排队：同一时刻只有一条命令在进行。不另开线程：每次读取少两次线程切换，
// 等锁时系统会提高持有者的优先级，排队的请求也不会超过发出请求的线程数。命令页和数据缓冲归谁使用见 UfsPort.h。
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
#include <kern/sched_prim.h>
#include <kern/thread_call.h>
#include <libkern/OSKextLib.h>
#include <libkern/crypto/sha2.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include "../Common/Registers.h"
#include "RootPolicy.h"
#include "UfsPort.h"

#define LOG(format, ...) IOLog("Gts7lUfs: " format "\n", ##__VA_ARGS__)

namespace {
// SM8250 的 GCC 和 apps SMMU，偏移来自 Linux 的 gcc-sm8250.c 和 sm8250.dtsi
constexpr uint64_t gccPage = 0x177000, smmuGlobal0 = 0x15000000, smmuSize = 0x100000;
constexpr unsigned gdscUfs = 0x04, axiClock = 0x10, ahbClock = 0x18, uniproClock = 0x5c, aggreClock = 0xcc;
// UFS 控制器和它的内联加密引擎各用一个 stream
constexpr uint16_t streams[] = {0x0e0, 0x4e0};
constexpr unsigned transferSize = UFS_MAX_TRANSFER;
// 识别阶段的命令应当立刻有答复。平时闪存整理数据时可能停顿很久，而放弃一条命令之后整块闪存就不能再用，
// 所以与 Linux 一样等 30 秒，写回缓存等 60 秒。QEMU 的磁盘在电脑忙的时候也会停顿几秒
constexpr uint32_t probeTimeout = 2000000, probeTimeoutQemu = 60000000, transferTimeout = 30000000, flushTimeout = 60000000, recordTimeout = 2000000;
constexpr unsigned recordBlocks = 64;  // 重启记录的大小。分区的最后一块留给启动菜单，见 src/dualboot/record.sh

void sha256(const void *bytes, size_t length, uint8_t digest[ROOT_DIGEST]) {
  SHA256_CTX context;
  SHA256_Init(&context);
  SHA256_Update(&context, bytes, length);
  SHA256_Final(digest, &context);
}
}

// ---- 控制器 ----

// 数据盘和自带的镜像有没有交给系统。找卷的一方在另一个线程里，靠它区分“还没有”和“不会有了”
enum DiskState : uint32_t { DISK_NONE, DISK_PENDING, DISK_FAILED, DISK_PUBLISHED };
static uint32_t dataState = DISK_NONE, imageState = DISK_NONE;
static void settle(uint32_t *state, enum DiskState value) { __atomic_store_n(state, value, __ATOMIC_RELEASE); }

class Gts7lUfsController : public IOService {
  OSDeclareDefaultStructors(Gts7lUfsController)
  Registers host, smmu;
  uint32_t smmuBanks[2] = {}; // 两个 stream 的上下文，0 表示没有
  IOBufferMemoryDescriptor *command = nullptr, *data = nullptr, *recordCommand = nullptr, *recordData = nullptr;
  struct ufs_port port = {};
  IOLock *gate = nullptr;         // 持有它才能 ufs_port_begin，等待的线程因此按优先级排队
  // 写入从接受到完成都持有共享锁，写回缓存时独占：之前接受的写入必须先完成，之后的不能插到前面
  IORWLock *order = nullptr;
  uint32_t commandTimeout = probeTimeout;
  volatile bool spinning = false; // panic 时不能睡眠
  bool reported = false;          // 控制器停下的原因已经记录过
  unsigned complaints = 0;
  uint32_t cutOff = 0;            // 收尾开始以后没有写完的写入请求
  uint64_t verifyTime = 0;        // 校验系统分区的总用时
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
  uint64_t tableEnd = 0;          // 开头的分区表之后的第一块
  static constexpr unsigned leafSlots = 512, leafBatch = 8;
  IOBufferMemoryDescriptor *snapshot = nullptr, *leaves = nullptr;
  uint32_t leafTags[leafSlots] = {}; // 卷号和页号加一，0 表示空

  bool adoptFirmwareState(bool sm8250);
  bool openStreams();
  IOBufferMemoryDescriptor *allocate(unsigned size, uint64_t *physical);
  bool startQueue();
  void logLink();
  static uint32_t portRead(void *me, uint32_t offset);
  static void portWrite(void *me, uint32_t offset, uint32_t value);
  static uint64_t portNow(void *);
  static void portWait(void *me, uint32_t microseconds);
  enum ufs_status run(const struct ufs_command *c, uint8_t lun, struct ufs_result *result, uint32_t timeout = 0);
  void reportFault();
  void failed(const char *what, enum ufs_status status, const struct ufs_result &r);
  void readPartitions(uint8_t lun, const struct ufs_capacity &capacity);
  bool preparePolicy(uint8_t lun, const struct ufs_capacity &capacity, const struct ufs_gpt &gpt, const uint8_t *table);
  void prepareRecord(uint8_t lun, const struct ufs_capacity &capacity, const struct ufs_gpt &gpt, const uint8_t *table, uint32_t index, uint64_t needed);
  IOReturn readRaw(uint8_t lun, const struct ufs_capacity &capacity, uint64_t lba, uint32_t blocks);
  const uint8_t *leafPage(unsigned index, uint32_t page, const struct ufs_capacity &capacity);
  bool verifyRange(const struct ufs_capacity &capacity, uint64_t lba, uint32_t blocks);
  bool identify(uint8_t lun, struct ufs_capacity *capacity, struct ufs_identity *identity);
  bool publish(uint8_t lun, const struct ufs_capacity &capacity, const struct ufs_identity &identity, bool dataDisk);
  enum DiskState publishImage(const struct ufs_identity &identity);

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
  // 每个请求先 accept，成功后不论结果都要 finish。不接受时 refuse 给出应当返回的错误。
  // 写入先取得 order 再登记：已经登记的写入都持有它，之后到来的写回缓存一定等得到它们
  bool accept(bool write = false) {
    if (write) IORWLockRead(order);
    if (ufs_port_accept(&port)) return true;
    if (write) IORWLockUnlock(order);
    return false;
  }
  void finish(bool write = false) {
    if (write) IORWLockUnlock(order);
    ufs_port_finish(&port);
  }
  IOReturn refuse();
  // 登记过的请求没有做完，是不是因为正在收尾。在 finish 之前调用：之后收尾的一方就会来核对
  bool interrupted(bool write) {
    if (!ufs_port_closing(&port)) return false;
    if (write) __atomic_add_fetch(&cutOff, 1, __ATOMIC_SEQ_CST);
    return true;
  }
  // 关机和重启前：不再接受请求，等已接受的做完，把设备的缓存写进闪存。返回 nullptr 表示全部写完，否则是没有写完的原因
  const char *close(unsigned milliseconds);
  // 重启记录。read 和 write 都是整个区域。write 在 panic 时也能用：不睡眠、不加锁、不分配内存，取不到就放弃
  size_t recordSize() const { return port.record.state == UFS_PORT_OFF ? 0 : recordBlocks * dataCapacity.block_size; }
  bool readRecord(void *bytes);
  bool writeRecord(void (*fill)(uint8_t *bytes, size_t length), bool last, bool panicked);
  bool isOnline() const { return ufs_port_usable(&port); }
  void progress(uint64_t *commands, uint32_t *accepted) const { *commands = port.count.commands; *accepted = port.accepted; }
  // 第 partition 个分区受校验时返回对应的记录
  const struct root_volume *verifiedVolume(uint32_t partition) const {
    for (unsigned i = 0; i < verifiedCount; i++) if (verified[i].partition == partition) return &verified[i].volume;
    return nullptr;
  }
};
OSDefineMetaClassAndStructors(Gts7lUfsController, IOService)
static Gts7lUfsController *storage; // 发布了磁盘的控制器

// ---- 磁盘 ----

class Gts7lUfsDisk : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(Gts7lUfsDisk)
  Gts7lUfsController *controller = nullptr;
  struct ufs_capacity capacity = {};
  struct ufs_identity identity = {};
  uint8_t lun = 0;
  uint64_t blocks = 0;            // 磁盘的大小；数据盘只有分区那么大
  bool dataDisk = false;
  const uint8_t *image = nullptr; // 不为空时，磁盘的内容就是内存里的这一块，只读
public:
  bool configure(Gts7lUfsController *owner, uint8_t unit, const struct ufs_capacity &c, const struct ufs_identity &id, uint64_t dataBlocks) {
    if (!init(nullptr)) return false;
    controller = owner; lun = unit; capacity = c; identity = id;
    dataDisk = dataBlocks != 0;
    blocks = dataDisk ? dataBlocks : c.blocks;
    return true;
  }
  // 内核里自带的 APFS 镜像。它和内核一起由启动镜像带来，不在闪存里
  bool configureImage(Gts7lUfsController *owner, const struct ufs_identity &id, const uint8_t *bytes, uint64_t size) {
    if (!init(nullptr)) return false;
    controller = owner; identity = id; image = bytes;
    capacity = {}; capacity.block_size = ROOT_BLOCK;
    capacity.blocks = blocks = size / ROOT_BLOCK;
    return blocks != 0;
  }
  bool isDataDisk() const { return dataDisk; }
  bool isImage() const { return image != nullptr; }
  // 数据盘上的内容没有校验，绝不能当作系统卷
  const struct root_volume *verifiedVolume(uint32_t partition) const { return dataDisk || image ? nullptr : controller->verifiedVolume(partition); }
  IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnNotWritable; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return identity.vendor; }
  char *getProductString() override { return identity.product; }
  char *getRevisionString() override { return identity.revision; }
  char *getAdditionalDeviceInfoString() override { return const_cast<char *>(image ? "memory, read-only" : dataDisk ? "UFS, iPadOS data" : "UFS, read-only"); }
  IOReturn reportBlockSize(UInt64 *value) override { *value = capacity.block_size; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = blocks - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override {
    *present = image || controller->isOnline();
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
  if (image) {
    const uint64_t wanted = count * capacity.block_size, copied = buffer->writeBytes(0, image + block * capacity.block_size, wanted);
    completion->action(completion->target, completion->parameter, copied == wanted ? kIOReturnSuccess : kIOReturnVMError, copied);
    return kIOReturnSuccess;
  }
  // 返回错误时由上层通知请求的发出者，所以没有接受的请求不能再调用 completion
  if (!controller->accept(write)) return controller->refuse();
  const uint32_t step = transferSize / capacity.block_size;
  uint64_t done = 0;
  IOReturn status = kIOReturnSuccess;
  while (done < count && status == kIOReturnSuccess) {
    uint32_t part = static_cast<uint32_t>(count - done < step ? count - done : step);
    status = dataDisk ? controller->transferData(capacity, block + done, part, buffer, done * capacity.block_size, write)
                      : controller->readBlocks(lun, capacity, block + done, part, buffer, done * capacity.block_size);
    if (status == kIOReturnSuccess) done += part;
  }
  const bool interrupted = status != kIOReturnSuccess && controller->interrupted(write);
  controller->finish(write);
  if (interrupted) controller->refuse();   // 晚一点才报错
  completion->action(completion->target, completion->parameter, status, done * capacity.block_size); // 可能立刻发出下一个请求，所以不能持有任何锁
  return kIOReturnSuccess;
}

// ---- 接管 ----

bool Gts7lUfsController::adoptFirmwareState(bool sm8250) {
  struct ufs_snapshot s = {};
  if (!sm8250) commandTimeout = probeTimeoutQemu;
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
  static const struct ufs_port_ops ops = {portRead, portWrite, portNow, portWait};
  command = allocate(UFS_PAGE_SIZE, &port.normal.page_pa);
  data = allocate(transferSize, &port.normal.data_pa);
  if (!command || !data) { LOG("no DMA memory"); return false; }
  port.ops = &ops;
  port.context = this;
  port.normal.page = static_cast<uint8_t *>(command->getBytesNoCopy());
  if (ufs_port_open(&port)) return true;
  LOG("request list not accepted (%08x%08x, expected %llx)", host.read(UFS_REG_UTRLBAU), host.read(UFS_REG_UTRLBA), port.normal.page_pa);
  return false;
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

uint32_t Gts7lUfsController::portRead(void *me, uint32_t offset) {
  uint32_t value = static_cast<Gts7lUfsController *>(me)->host.read(offset);
  barrier(); // 看到完成以后才能读控制器写回的内容
  return value;
}
void Gts7lUfsController::portWrite(void *me, uint32_t offset, uint32_t value) {
  barrier(); // 敲门铃之前，请求和数据必须已经写进内存
  static_cast<Gts7lUfsController *>(me)->host.write(offset, value);
}
uint64_t Gts7lUfsController::portNow(void *) {
  uint64_t nanoseconds;
  absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
  return nanoseconds / NSEC_PER_USEC;
}
void Gts7lUfsController::portWait(void *me, uint32_t microseconds) {
  if (microseconds < 50 || static_cast<Gts7lUfsController *>(me)->spinning) return IODelay(microseconds);
  // IOSleep 最短 1 毫秒，比多数命令本身还长。系统会推迟普通的定时器来省电，后台线程可以推迟几毫秒，
  // 而它持有闪存时前台的读取也在等，所以要求准时
  uint64_t deadline;
  clock_interval_to_deadline(microseconds, kMicrosecondScale, &deadline);
  assert_wait_deadline_with_leeway(me, THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL, deadline, 0);
  thread_block(THREAD_CONTINUE_NULL);
}

// 控制器停下之后只记录一次。之后所有请求都直接报错，这两块内存也不再释放
void Gts7lUfsController::reportFault() {
  if (reported) return;
  reported = true;
  const auto &f = port.fault;
  LOG("controller stopped: doorbell %08x is %08x hcs %08x errors %08x %08x %08x %08x %08x", f.doorbell, f.interrupts, f.status,
      f.errors[0], f.errors[1], f.errors[2], f.errors[3], f.errors[4]);
  if (smmu.base) LOG("SMMU global fault %08x %08x %08x", smmu.read(0x48), smmu.read(0x50), smmu.read(0x54));
  for (uint32_t bank : smmuBanks)
    if (bank) LOG("SMMU bank fault %08x at %08x%08x", smmu.read(bank + 0x58), smmu.read(bank + 0x64), smmu.read(bank + 0x60));
}

// 调用者持有 0 号槽
enum ufs_status Gts7lUfsController::run(const struct ufs_command *c, uint8_t lun, struct ufs_result *result, uint32_t timeout) {
  enum ufs_status status = ufs_port_send(&port, c, lun, timeout ? timeout : commandTimeout, result);
  if (status == UFS_PENDING) reportFault();
  return status;
}

void Gts7lUfsController::failed(const char *what, enum ufs_status status, const struct ufs_result &r) {
  LOG("%s: %s (ocs %x response %x scsi %x sense %x/%x/%x)", what, ufs_status_name(status), r.ocs, r.response,
      r.scsi_status, r.sense_key, r.asc, r.ascq);
}

// 读到 data 里。调用者持有 0 号槽
IOReturn Gts7lUfsController::readRaw(uint8_t lun, const struct ufs_capacity &capacity, uint64_t lba, uint32_t blocks) {
  struct ufs_command c;
  struct ufs_result r = {};
  if (!ufs_cmd_read(&c, lba, blocks, capacity.block_size, capacity.blocks)) return kIOReturnBadArgument;
  enum ufs_status status = run(&c, lun, &r);
  if (status == UFS_OK) return kIOReturnSuccess;
  if (complaints++ < 20) failed("read", status, r);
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
  IOReturn result = kIOReturnOffline;
  IOLockLock(gate);
  if (ufs_port_begin(&port)) {
    result = readRaw(lun, capacity, lba, blocks);
    const void *bytes = data->getBytesNoCopy();
    if (result == kIOReturnSuccess && restricted) {
      // data 是设备可写的非缓存内存：先复制出来，校验和交付都用副本
      const uint64_t start = mach_absolute_time();
      memcpy(snapshot->getBytesNoCopy(), bytes, length);
      bytes = snapshot->getBytesNoCopy();
      if (lun != verifiedLun || !verifyRange(capacity, lba, blocks)) result = kIOReturnNotPermitted;
      verifyTime += mach_absolute_time() - start;
    }
    if (result == kIOReturnSuccess && buffer->writeBytes(offset, bytes, length) != length) result = kIOReturnVMError;
    ufs_port_end(&port);
  }
  IOLockUnlock(gate);
  return result;
}

IOReturn Gts7lUfsController::transferData(const struct ufs_capacity &capacity, uint64_t block, uint32_t blocks,
                                          IOMemoryDescriptor *buffer, uint64_t offset, bool write) {
  const struct ufs_window &window = port.normal.window;
  IOByteCount length = static_cast<IOByteCount>(blocks) * capacity.block_size;
  if (!blocks || block >= window.blocks || blocks > window.blocks - block || length > transferSize) return kIOReturnBadArgument;
  uint64_t lba = window.first + block;
  IOReturn result = kIOReturnOffline;
  IOLockLock(gate);
  // 取得之前不能碰 data：它可能还属于一条没有等到结果的写入，那条写入随时会从这里取数据
  if (ufs_port_begin(&port)) {
    if (!write) {
      result = readRaw(window.lun, capacity, lba, blocks);
      if (result == kIOReturnSuccess && buffer->writeBytes(offset, data->getBytesNoCopy(), length) != length) result = kIOReturnVMError;
    } else {
      struct ufs_command c;
      struct ufs_result r = {};
      if (buffer->readBytes(offset, data->getBytesNoCopy(), length) != length) result = kIOReturnVMError;
      else if (!ufs_cmd_write(&c, lba, blocks, capacity.block_size, capacity.blocks)) result = kIOReturnBadArgument;
      else {
        enum ufs_status status = run(&c, window.lun, &r);
        result = status == UFS_OK ? kIOReturnSuccess : kIOReturnIOError;
        if (status != UFS_OK && complaints++ < 20) {
          LOG("write of %u blocks at data block %llu failed", blocks, block);
          failed("write", status, r);
        }
      }
    }
    ufs_port_end(&port);
  }
  IOLockUnlock(gate);
  return result;
}

// 把设备自己的写缓存写入闪存。APFS 依靠它保证先后顺序，所以失败必须上报
IOReturn Gts7lUfsController::synchronizeData() {
  if (!accept()) return refuse();
  struct ufs_command c;
  struct ufs_result r = {};
  enum ufs_status status = UFS_HOST_ERROR;
  ufs_cmd_synchronize_cache(&c);
  IORWLockWrite(order); // 等到在它之前接受的写入都有了结果
  IOLockLock(gate);
  if (ufs_port_begin(&port)) {
    status = run(&c, port.normal.window.lun, &r, flushTimeout);
    if (status != UFS_OK) failed("synchronize cache", status, r);
    ufs_port_end(&port);
  }
  IOLockUnlock(gate);
  IORWLockUnlock(order);
  const bool late = status != UFS_OK && interrupted(false);
  finish();
  if (late) return refuse();
  return status == UFS_OK ? kIOReturnSuccess : kIOReturnIOError;
}

// 收尾之后机器马上就要断电。这时报错会让正在换页的程序出错，launchd 出错更会引起 panic，把关机变成重启，所以先等着
IOReturn Gts7lUfsController::refuse() {
  for (unsigned waited = 0; ufs_port_closing(&port) && waited < 20; waited++) IOSleep(1000);
  return kIOReturnOffline;
}

const char *Gts7lUfsController::close(unsigned milliseconds) {
  const uint64_t start = portNow(nullptr), deadline = start + milliseconds * 1000ull;
  ufs_port_stop_accepting(&port, deadline);
  // 到了期限，正在进行的命令最多再等 1 秒，后面的不再发出，之后它们的线程还要一点时间退出来
  while (!ufs_port_drained(&port) && portNow(nullptr) < deadline + 2000000) IOSleep(1);
  if (!ufs_port_drained(&port)) {
    LOG("%u requests still running after %llu ms, doorbell %08x", port.accepted, (portNow(nullptr) - start) / 1000, host.read(UFS_REG_UTRLDBR));
    return ufs_port_lost(&port) ? "the controller stopped answering" : "requests still running";
  }
  const char *problem = nullptr;
  IOLockLock(gate);
  if (ufs_port_begin(&port)) {
    struct ufs_command c;
    struct ufs_result r = {};
    enum ufs_status status = UFS_OK;
    ufs_cmd_synchronize_cache(&c);
    port.deadline = 0;
    // 设备明确说没有做成时再试。没有等到结果时槽已经作废，不会再发
    for (int attempt = 0; attempt < 3 && port.normal.window.blocks; attempt++)
      if ((status = run(&c, port.normal.window.lun, &r, 5000000)) == UFS_OK || status == UFS_PENDING) break;
    if (status != UFS_OK) { failed("last synchronize cache", status, r); problem = "the device did not write its cache"; }
    ufs_port_close(&port);
  } else problem = ufs_port_lost(&port) ? "the controller stopped answering" : "closed before";
  IOLockUnlock(gate);
  if (cutOff) LOG("%u writes were cut off", cutOff);
  if (!problem && cutOff) problem = "some writes were cut off";
  uint64_t verified = 0;
  absolutetime_to_nanoseconds(verifyTime, &verified);
  LOG("closed in %llu ms: %s", (portNow(nullptr) - start) / 1000, problem ? problem : "everything written");
  LOG("%llu commands, %llu ms on the device, slowest %u us, %llu repeated, %llu ms verifying", port.count.commands, port.count.busy_us / 1000,
      port.count.slowest_us, port.count.retries, verified / NSEC_PER_MSEC);
  return problem;
}

bool Gts7lUfsController::readRecord(void *bytes) {
  const size_t size = recordSize();
  bool done = false;
  if (!size || !accept()) return false;
  IOLockLock(gate);
  if (ufs_port_begin(&port)) {
    done = readRaw(port.record.window.lun, dataCapacity, port.record.window.first, recordBlocks) == kIOReturnSuccess;
    if (done) memcpy(bytes, data->getBytesNoCopy(), size);
    ufs_port_end(&port);
  }
  IOLockUnlock(gate);
  finish();
  return done;
}

bool Gts7lUfsController::writeRecord(void (*fill)(uint8_t *bytes, size_t length), bool last, bool panicked) {
  if (!recordSize() || !ufs_record_begin(&port, last)) return false;
  spinning = panicked;
  struct ufs_command c;
  struct ufs_result r = {};
  fill(static_cast<uint8_t *>(recordData->getBytesNoCopy()), recordSize());
  bool done = ufs_cmd_write(&c, port.record.window.first, recordBlocks, dataCapacity.block_size, dataCapacity.blocks) &&
              ufs_record_send(&port, &c, 0, recordTimeout, &r) == UFS_OK;
  ufs_cmd_synchronize_cache(&c);
  done = done && ufs_record_send(&port, &c, 0, recordTimeout, &r) == UFS_OK;
  ufs_record_end(&port);
  return done;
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
  uint32_t hashIndex = 0;
  unsigned count = policy ? root_policy_parse(static_cast<const uint8_t *>(policy->getBytesNoCopy()), policy->getLength(), volumes, &needed) : 0;
  OSSafeReleaseNULL(property);
  if (!count || capacity.block_size != ROOT_BLOCK) return false;
  for (uint32_t i = 0; i < gpt.entry_count; i++) {
    struct ufs_partition p;
    if (ufs_gpt_partition(&gpt, table, i, &p) <= 0) continue;
    uint64_t size = p.last - p.first + 1;
    if (!strcmp(p.name, "ipados-hashes") && size >= needed) { hashes = p.first; hashIndex = i; }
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
  uint32_t index = 0;
  for (uint32_t i = 0; i < gpt.entry_count; i++) {
    struct ufs_partition p;
    if (ufs_gpt_partition(&gpt, table, i, &p) <= 0 || strcmp(p.name, "ipados-data") || memcmp(p.type, apfs, 16)) continue;
    matches++;
    index = i;
    found = {p.first, p.last - p.first + 1, capacity.block_size, lun};
  }
  // 与其他任何分区重叠时不启用
  if (matches == 1 && ufs_gpt_exclusive(&gpt, table, index, found.first, found.blocks)) {
    port.normal.window = found;
    LOG("ipados-data: blocks %llu-%llu writable", found.first, found.first + found.blocks - 1);
  } else LOG("no usable ipados-data partition (%u found%s)", matches, matches == 1 ? ", it overlaps another one" : "");
  prepareRecord(lun, capacity, gpt, table, hashIndex, needed);
  verifiedLun = lun;
  verifiedCount = count;
  tableEnd = gpt.table_lba + gpt.table_blocks;
  return true;
}

// 重启记录放在 ipados-hashes 分区末尾。校验数据只用到分区的开头，后面的块不属于任何文件系统，也不会被别的程序分配
void Gts7lUfsController::prepareRecord(uint8_t lun, const struct ufs_capacity &capacity, const struct ufs_gpt &gpt, const uint8_t *table,
                                       uint32_t index, uint64_t needed) {
  static const uint8_t kind[16] = {0x0a, 0x2d, 0x0f, 0x5b, 0x0e, 0x6f, 0x57, 0x4c, 0x9e, 0x0b, 0x67, 0x74, 0x37, 0x6c, 0x68, 0x73};
  uint32_t mode = 0;
  struct ufs_partition p;
  if (!PE_parse_boot_argn("gts7l-last", &mode, sizeof(mode)) || !mode) return;
  if (ufs_gpt_partition(&gpt, table, index, &p) <= 0 || memcmp(p.type, kind, sizeof(kind)) || p.last - p.first < needed + recordBlocks ||
      !ufs_gpt_exclusive(&gpt, table, index, p.last - recordBlocks, recordBlocks)) return LOG("no room for the last record");
  recordCommand = allocate(UFS_PAGE_SIZE, &port.record.page_pa);
  recordData = allocate(recordBlocks * capacity.block_size, &port.record.data_pa);
  if (!recordCommand || !recordData) return LOG("no memory for the last record");
  port.record.page = static_cast<uint8_t *>(recordCommand->getBytesNoCopy());
  port.record.window = {p.last - recordBlocks, recordBlocks, capacity.block_size, lun};
  LOG("last record: blocks %llu-%llu %s", port.record.window.first, p.last - 1, ufs_record_open(&port) ? "writable" : "not available, only one request slot");
}

bool Gts7lUfsController::publish(uint8_t lun, const struct ufs_capacity &capacity, const struct ufs_identity &identity, bool dataDisk) {
  // 父类在预链接的 IOStorageFamily 里，必须先启动它
  OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
  if (loaded != kOSReturnSuccess) { LOG("IOStorageFamily unavailable (%x)", loaded); return false; }
  auto *disk = OSTypeAlloc(Gts7lUfsDisk);
  if (!disk || !disk->configure(this, lun, capacity, identity, dataDisk ? port.normal.window.blocks : 0) || !disk->attach(this)) {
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
  // 不论从哪里返回，都要有一个结果
  struct Outcome {
    enum DiskState data = DISK_FAILED, image = DISK_FAILED;
    Outcome() { settle(&dataState, DISK_PENDING); settle(&imageState, DISK_PENDING); }
    ~Outcome() { settle(&dataState, data); settle(&imageState, image); }
  } outcome;
  bool sm8250 = isCompatible(provider, "qcom,sm8250-ufshc");
  if (!sm8250 && !isCompatible(provider, "jedec,ufs-2.0")) return false;
  gate = IOLockAlloc();
  order = IORWLockAlloc();
  if (!gate || !order || provider->getResources() != kIOReturnSuccess ||
      !host.adopt(provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache)) || host.map->getLength() < 0x100) {
    LOG("cannot map the controller");
    return false;
  }
  LOG("mode %u, controller at %llx", mode, static_cast<uint64_t>(host.map->getPhysicalAddress()));
  if (!adoptFirmwareState(sm8250) || (sm8250 && !openStreams()) || !startQueue()) return false;
  logLink();

  struct ufs_result r = {};
  enum ufs_status status = ufs_port_nop(&port, commandTimeout, &r);
  if (status != UFS_OK) { reportFault(); failed("nop", status, r); return false; }
  LOG("device answers NOP");

  struct ufs_command c;
  uint32_t present = 0;
  ufs_cmd_report_luns(&c, 4096);
  status = run(&c, UFS_LUN_REPORT_LUNS, &r);
  int count = status == UFS_OK || status == UFS_SHORT_READ
    ? ufs_parse_luns(static_cast<const uint8_t *>(data->getBytesNoCopy()), r.transferred, &present) : -1;
  if (count < 0) { failed("report luns", status, r); return false; }
  LOG("%d logical units, bitmap %08x", count, present);

  // 磁盘一发布，系统马上就会来读，而 0 号槽到这里为止一直由本线程持有。所以全部询问完、归还之后才发布
  bool found = false, published = false;
  struct ufs_capacity capacity;
  struct ufs_identity identity;
  for (uint8_t lun = 0; lun < 32 && isOnline(); lun++) {
    struct ufs_capacity size;
    struct ufs_identity name;
    if (!(present >> lun & 1) || !identify(lun, &size, &name) || lun != wanted) continue;
    readPartitions(lun, size);
    capacity = size; identity = name; found = true;
  }
  // 真机上只发布受校验的系统分区；Android 的分区不交给系统
  restricted = verifiedCount || sm8250;
  const bool wantedOnline = found && isOnline() && mode >= 2 && (verifiedCount || !restricted);
  if (wantedOnline) dataCapacity = capacity;
  if (commandTimeout < transferTimeout) commandTimeout = transferTimeout;
  ufs_port_end(&port);
  if (wantedOnline) {
    published = publish(wanted, capacity, identity, false);
    if (published) { retain(); storage = this; }
    if (!port.normal.window.blocks) outcome.data = DISK_NONE;
    else if (published && publish(wanted, capacity, identity, true)) outcome.data = DISK_PUBLISHED;
    if (published) outcome.image = publishImage(identity);
  }
  LOG("done, %s", published ? "disk available" : isOnline() ? "no disk published" : "controller stopped");
  return true;
}

void Gts7lUfsController::free() {
  if (host.base && command) {
    // 只有所有请求都有了结果，才能交还控制器使用过的内存。没有等到结果的，即使门铃后来清零也不能证明它不再写
    const bool pending = host.read(UFS_REG_UTRLDBR) || ufs_port_lost(&port) || port.record.state == UFS_PORT_LOST;
    host.write(UFS_REG_UTRLRSR, 0);
    if (pending) command = data = recordCommand = recordData = nullptr;
  }
  OSSafeReleaseNULL(recordCommand);
  OSSafeReleaseNULL(recordData);
  OSSafeReleaseNULL(command);
  OSSafeReleaseNULL(data);
  OSSafeReleaseNULL(snapshot);
  OSSafeReleaseNULL(leaves);
  for (auto &v : verified) OSSafeReleaseNULL(v.directory);
  host.release();
  smmu.release();
  if (gate) { IOLockFree(gate); gate = nullptr; }
  if (order) { IORWLockFree(order); order = nullptr; }
  IOService::free();
}

// 给 Gts7lPlatform 的 LastLog.cpp 和 Shutdown.cpp 使用
extern "C" size_t gts7l_ufs_record_size(void) { return storage ? storage->recordSize() : 0; }
extern "C" bool gts7l_ufs_record_read(void *bytes) { return storage && storage->readRecord(bytes); }
extern "C" bool gts7l_ufs_record_write(void (*fill)(uint8_t *bytes, size_t length), bool last, bool panicked) { return storage && storage->writeRecord(fill, last, panicked); }
extern "C" const char *gts7l_ufs_close(unsigned milliseconds) { return storage ? storage->close(milliseconds) : nullptr; }
extern "C" bool gts7l_ufs_progress(uint64_t *commands, uint32_t *accepted) {
  *commands = 0; *accepted = 0;
  if (!storage) return false;
  storage->progress(commands, accepted);
  return storage->isOnline();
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
// 供补丁 data-volume.patch 使用：找到数据盘上的 APFS 卷。返回 0 表示找到，ENOENT 表示本来就没有这个磁盘，ENODEV 表示没有发布成功，
// ETIMEDOUT 表示等不到驱动得出结果，ENXIO 表示磁盘有了、等不到唯一可用的卷

// 在 state 对应的磁盘上等 UUID 是 volume 的 APFS 卷出现，取得它的设备。
// 期限从第一次查找开始，几次查找共用，所以无论缺了什么，启动最多因此多等 10 秒
static int volumeDevice(const uint32_t *state, bool (*wanted)(const Gts7lUfsDisk *), const char *volume, dev_t *device, char *path, size_t size) {
  static uint64_t deadline;
  if (!deadline) clock_interval_to_deadline(10, kSecondScale, &deadline);
  auto onDisk = [&](IOService *media) {
    for (IOService *p = media; p; p = p->getProvider())
      if (auto *disk = OSDynamicCast(Gts7lUfsDisk, p)) return wanted(disk);
    return false;
  };
  for (;; IOSleep(20)) {
    const uint32_t now = __atomic_load_n(state, __ATOMIC_ACQUIRE);
    if (now == DISK_NONE) return ENOENT;
    if (now == DISK_FAILED) return ENODEV;
    IOService *media = now == DISK_PENDING ? nullptr : onlyMedia([&](IOService *m) {
      auto *uuid = OSDynamicCast(OSString, m->getProperty("UUID"));
      return uuid && uuid->isEqualTo(volume) && onDisk(m);
    });
    auto *name = media ? OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey)) : nullptr;
    bool usable = name && deviceOfMedia(media, device) &&
                  static_cast<size_t>(snprintf(path, size, "/dev/%s", name->getCStringNoCopy())) < size;
    OSSafeReleaseNULL(media);
    if (usable) return 0;
    if (mach_absolute_time() >= deadline) return now == DISK_PENDING ? ETIMEDOUT : ENXIO;
  }
}

extern "C" int gts7l_data_device(dev_t *device, char *path, size_t size) {
  // 卷的 UUID 由 src/system/make-data.py 固定
  return volumeDevice(&dataState, [](const Gts7lUfsDisk *disk) { return disk->isDataDisk(); }, "7E870DA7-A000-4B1D-9C35-54375769F150", device, path, size);
}

// ---- 自带的镜像 ----
// iPadOS 把 Safari 等应用的组件放在另一个系统镜像 App Cryptex 里，约 10 MB。它和内核一起编译进来（没有时长度是 0），当作只读磁盘交给系统，
// 由 data-volume.patch 挂到系统找它的位置。里面的程序仍然要在信任列表里才能运行

extern "C" const uint8_t gts7l_app_image_start[], gts7l_app_image_end[], gts7l_app_uuid_start[];
static uint64_t imageSize() { return static_cast<uint64_t>(gts7l_app_image_end - gts7l_app_image_start); }

enum DiskState Gts7lUfsController::publishImage(const struct ufs_identity &identity) {
  const uint64_t size = imageSize();
  if (!size) { LOG("no App Cryptex in this kernel"); return DISK_NONE; }
  auto *disk = OSTypeAlloc(Gts7lUfsDisk);
  const bool attached = disk && disk->configureImage(this, identity, gts7l_app_image_start, size) && disk->attach(this);
  const bool started = attached && disk->start(this);
  if (started) disk->registerService();
  else if (attached) disk->detach(this);
  OSSafeReleaseNULL(disk);
  LOG("App Cryptex, %llu bytes: %s", size, started ? "published from memory" : "NOT published");
  return started ? DISK_PUBLISHED : DISK_FAILED;
}

// 返回值与 gts7l_data_device 相同。卷的编号在编译时从镜像里取出
extern "C" int gts7l_app_image_device(dev_t *device, char *path, size_t size) {
  char uuid[37] = "";
  if (imageSize()) root_uuid_text(gts7l_app_uuid_start, uuid);
  return volumeDevice(&imageState, [](const Gts7lUfsDisk *disk) { return disk->isImage(); }, uuid, device, path, size);
}

// 供补丁 verified-volume.patch 使用：设备是不是在自带的镜像上。它的内容在编译时与苹果清单里的摘要核对过，之后和内核在一起，只读，与内核一样可信
extern "C" int gts7l_app_image_trusted(dev_t device) {
  IOService *media = onlyMedia([&](IOService *m) { dev_t d; return deviceOfMedia(m, &d) && d == device; });
  bool own = false;
  for (IOService *p = media; p && !own; p = p->getProvider())
    if (auto *disk = OSDynamicCast(Gts7lUfsDisk, p)) own = disk->isImage();
  OSSafeReleaseNULL(media);
  return own;
}
