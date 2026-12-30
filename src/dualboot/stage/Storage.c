// 上次的选择。存在 ipados-hashes 分区的最后一块：分区有 18432 块，校验数据只占前 18033 块，再往前 64 块是 iPadOS 的重启日志。
//
// 沿用引导器留下的 UFS 链路，和 iPadOS 里的 Gts7lUfs 驱动做法相同，请求也由同一份 UfsCore.c 构造和检查。
// 状态有任何不对就不访问；用完把请求队列的寄存器改回原值，后面的系统看到的控制器没有变化。
// 只有一处写入：先读到有效的记录（里面写着它自己的块号），才会改写这一块；窗口只有这一块大。
// SPDX-License-Identifier: MIT
#include "../../device/package/Gts7lUfs/UfsCore.h"
#include "Hardware.h"
#include "Record.h"
#include "Stage.h"

// SM8250 的 GCC 和 apps SMMU，偏移来自 Linux 的 gcc-sm8250.c 和 sm8250.dtsi
#define GCC_UFS 0x00177000
#define SMMU 0x15000000
#define TIMEOUT_MS 2000
#define STOP_MS 100         // 停用控制器后等它确认的时间，Linux 的 ufshcd_hba_stop 只等 1 毫秒
#define JOURNAL 64          // 记录前面留给 iPadOS 重启日志的块数

static _Alignas(4096) uint8_t command[UFS_PAGE_SIZE];
static _Alignas(4096) uint8_t data[4 * 4096];
static struct ufs_window window;   // 只有找到有效记录后才打开，大小一块
static struct { uint32_t enable, low, high, run; } before;
static uint32_t version;           // 接管时读到的版本号，以后用来判断寄存器读不读得到
static uint64_t blocks, place;
static bool ready, dead;
static volatile bool unconfirmed;   // 异常处理也读它，所以要在写寄存器之前真正写进内存

static uint32_t host(unsigned offset) { return read32(UFS_HOST + offset); }
static void set_host(unsigned offset, uint32_t value) { write32(UFS_HOST + offset, value); }

#ifndef QEMU_TEST
// 两个 stream 都要不经转换地通过 SMMU。这里只看不改
static bool stream_open(uint16_t stream) {
  static uint32_t smr[128], s2cr[128];
  const uint32_t scr0 = read32(SMMU), id1 = read32(SMMU + 0x24);
  uint32_t count = read32(SMMU + 0x20) & 0xff;
  if (count > 128) count = 128;
  for (uint32_t i = 0; i < count; i++) { smr[i] = read32(SMMU + 0x800 + 4 * i); s2cr[i] = read32(SMMU + 0xc00 + 4 * i); }
  int entry;
  const enum ufs_stream way = ufs_smmu_stream(scr0, smr, s2cr, count, stream, &entry);
  uint32_t control = 0;
  if (way == UFS_STREAM_TRANSLATED) control = read32(SMMU + ufs_smmu_bank_offset(id1, s2cr[entry] & 0xff));
  LOG("storage: stream %x way %u entry %x sctlr %x", stream, (uint32_t)way, (uint32_t)entry, control);
  return way == UFS_STREAM_BYPASS || (way == UFS_STREAM_TRANSLATED && !(control & 1));
}
#endif

// 控制器的电源和时钟都开着。关着时读它的寄存器，得到什么都不能信，总线还可能卡住；GCC 的寄存器这时仍然读得到
static bool powered(void) {
#ifdef QEMU_TEST   // QEMU 里没有 GCC
  return true;
#else
  const struct ufs_snapshot s = {.has_gcc = true, .gdsc = read32(GCC_UFS + 0x04), .axi = read32(GCC_UFS + 0x10), .ahb = read32(GCC_UFS + 0x18)};
  LOG("storage: gdsc %x ahb %x axi %x", s.gdsc, s.ahb, s.axi);
  return ufs_check_clocks(&s) == UFS_ADOPT_OK;
#endif
}

static bool adopt(void) {
  if (!powered()) return false;
  struct ufs_snapshot s = {0};
  s.cap = host(UFS_REG_CAP);
  s.version = host(UFS_REG_VER);
  s.hce = host(UFS_REG_HCE);
  s.hcs = host(UFS_REG_HCS);
  s.doorbell = host(UFS_REG_UTRLDBR);
  s.task_doorbell = host(UFS_REG_UTMRLDBR);
  const enum ufs_verdict verdict = ufs_check_host(&s);
  LOG("storage: cap %x version %x hce %x hcs %x doorbell %x verdict %u", s.cap, s.version, s.hce, s.hcs, s.doorbell, (uint32_t)verdict);
  if (verdict != UFS_ADOPT_OK || s.version == UINT32_MAX) return false;
  version = s.version;
#ifndef QEMU_TEST
  if (!stream_open(0x0e0) || !stream_open(0x4e0)) return false;
#endif
  return true;
}

static void set_queue(uint32_t low, uint32_t high, uint32_t run) {
  set_host(UFS_REG_UTRLRSR, 0);
  set_host(UFS_REG_UTRLBA, low);
  set_host(UFS_REG_UTRLBAU, high);
  set_host(UFS_REG_UTRLRSR, run);
}

// 现在读到的，是不是停下以后应有的样子：使能位是 0，发出的请求也随着停用清掉了。
// 寄存器没有应答时可能读成 0、全 1 或者别的寄存器的值，所以前后各读一次版本号，都要与接管时相同
static bool looks_stopped(void) {
  if (!powered()) return false;
  const uint32_t first = host(UFS_REG_VER), enable = host(UFS_REG_HCE), doorbell = host(UFS_REG_UTRLDBR), last = host(UFS_REG_VER);
  LOG("storage: hce %x doorbell %x, version %x %x, was %x", enable, doorbell, first, last, version);
  return first == version && last == version && !(enable & 1) && !doorbell;
}

// 停用或者复位以后，控制器确实停下了没有。先等使能位变成 0（UFSHCI 规范：这时控制器做完了复位），
// 再隔 10 毫秒前后各看一次。有一处矛盾就不算停下，不再等它变好。最多约 0.1 秒
static bool stopped(void) {
  if (!powered()) return false;
  const uint32_t start = milliseconds();
  do delay_us(1000);
  while ((host(UFS_REG_HCE) & 1) && milliseconds() - start < STOP_MS);
  if (!looks_stopped()) return false;
  delay_us(10000);
  return looks_stopped();
}

// 控制器以后可能还会写这里的缓冲区，而这段内存马上要交给系统，所以把控制器整个停掉。
// 写进去不等于已经停下，要由 stopped 确认；没有确认时，这段内存不能交给别人。
// 时钟关着时写不进去，请求也只是暂停：安卓打开时钟以后，它可能接着写内存。所以也算没有停下
static void disable(void) {
  if (powered()) {
    set_host(UFS_REG_UTRLRSR, 0);
    set_host(UFS_REG_HCE, 0);
    unconfirmed = !stopped();
  }
  LOG("storage: %s", unconfirmed ? "NOT stopped" : "stopped");
}

// 安卓会重新初始化控制器；iPadOS 依靠引导器留下的链路，这次就不能启动了
static void halt(void) {
  dead = true;
  LOG("storage: no usable answer, is %x hcs %x, stopping the controller", host(UFS_REG_IS), host(UFS_REG_HCS));
  disable();
}

#ifndef QEMU_TEST
// 复位整个控制器，它发起的内存访问也随之停止。寄存器和步骤来自 Linux v6.12：
//   gcc-sm8250.c  GCC_UFS_PHY_BCR 在 GCC（sm8250.dtsi：0x00100000）的 0x77000，第 0 位
//   reset.c       写 1 进入复位，写 0 放开，每次写完读回一次
//   ufs-qcom.c    ufs_qcom_host_reset：进入复位后等 200 微秒，放开后等 1000 微秒，这期间不访问控制器
// Linux 停用控制器没有得到确认时，也是记一条日志就这样复位（ufshcd.c 的 ufshcd_hba_stop 和 ufshcd_hba_execute_hce）。
// 平板的设备树里 ufshc@1d84000 的 core_reset 同样指向 GCC 的 33 号，即 GCC_UFS_PHY_BCR
static void reset(void) {
  const uint32_t others = read32(GCC_UFS) & ~1u;
  write32(GCC_UFS, others | 1);
  (void)read32(GCC_UFS);
  delay_us(200);
  write32(GCC_UFS, others);
  const uint32_t control = read32(GCC_UFS);
  delay_us(1000);
  unconfirmed = (control & 1) || !stopped();
  LOG("storage: reset %x, %s", control, unconfirmed ? "NOT stopped" : "stopped");
}
#endif

static enum ufs_status run(const struct ufs_command *c) {
  enum ufs_status status = UFS_HOST_ERROR;
  struct ufs_result result;
  for (int attempt = 0; attempt < 4; attempt++) {
    const uint64_t page = (uint64_t)command;
    if (dead || !ufs_prepare(command, page, c, 0, (uint64_t)data, &window) || !ufs_guard(command, page, &window)) return UFS_HOST_ERROR;
    set_host(UFS_REG_IS, host(UFS_REG_IS));
    unconfirmed = true;   // 从这时起，直到确认做完或者确认停下，控制器都可能在写这里的内存。中途出现异常也算
    set_host(UFS_REG_UTRLDBR, 1);
    const uint32_t start = milliseconds();
    while ((host(UFS_REG_UTRLDBR) & 1) && !(host(UFS_REG_IS) & UFS_IS_FATAL) && milliseconds() - start < TIMEOUT_MS) { }
    // 怎样才算做完，与日用驱动的 UfsPort.c 相同：请求位清了，没有致命错误，而且结果已经写回（不再是发出时填的初值）。
    // 缺一样就说不清控制器有没有放开这块内存
    const bool answered = !(host(UFS_REG_UTRLDBR) & 1) && !(host(UFS_REG_IS) & UFS_IS_FATAL);
    barrier();
    status = answered ? ufs_decode(command, &result) : UFS_PENDING;
    if (status == UFS_PENDING) {
      halt();
      return UFS_PENDING;
    }
    unconfirmed = false;
    if (status == UFS_BUSY_RETRY) delay_us(10000);
    else if (status != UFS_UNIT_ATTENTION) break;
  }
  if (status != UFS_OK) LOG("storage: command %x status %u ocs %u scsi %u", c->cdb[0], (uint32_t)status, result.ocs, result.scsi_status);
  return status;
}

static bool read_blocks(uint64_t lba, uint32_t count) {
  struct ufs_command c;
  return ufs_cmd_read(&c, lba, count, 4096, blocks) && run(&c) == UFS_OK;
}

// 名称是 name 的分区。类型要对，范围要有效，而且只能有一个；有疑问时返回 -1
static int find_partition(const struct ufs_gpt *gpt, const char *name, const uint8_t *type, struct ufs_partition *part) {
  int found = -1;
  for (uint32_t i = 0; i < gpt->entry_count; i++) {
    struct ufs_partition p;
    const int state = ufs_gpt_partition(gpt, data, i, &p);
    if (!state) continue;
    unsigned n = 0;
    while (name[n] && p.name[n] == name[n]) n++;
    if (p.name[n] != name[n]) continue;
    bool same = state > 0 && found < 0;
    for (unsigned k = 0; k < 16; k++) same &= p.type[k] == type[k];
    if (!same) return -1;
    *part = p;
    found = (int)i;
  }
  return found;
}

// 一个系统分区的校验数据占的块数：每块内容 32 字节摘要，再加上这些摘要的目录，见 make-disk.py
static uint64_t hash_blocks(const struct ufs_partition *part) {
  const uint64_t leaves = (part->last - part->first + 1 + 127) / 128;
  return leaves + (leaves + 127) / 128;
}

// 记录放在 ipados-hashes 的最后一块。分区表里的类型、空间和重叠都要对，否则不知道那一块属于谁，这次不用记忆功能
static bool find_place(void) {
  // 分区表里的字节顺序，与 src/partition/plan.py 里的 HASHES 和 APFS 相同
  static const uint8_t hashes[16] = {0x0a, 0x2d, 0x0f, 0x5b, 0x0e, 0x6f, 0x57, 0x4c, 0x9e, 0x0b, 0x67, 0x74, 0x37, 0x6c, 0x68, 0x73};
  static const uint8_t apfs[16] = {0xef, 0x57, 0x34, 0x7c, 0, 0, 0xaa, 0x11, 0xaa, 0x11, 0, 0x30, 0x65, 0x43, 0xec, 0xac};
  struct ufs_command c;
  struct ufs_capacity capacity;
  struct ufs_gpt gpt;
  struct ufs_partition part, os, system;
  ufs_cmd_read_capacity(&c);
  if (run(&c) != UFS_OK || !ufs_parse_capacity(data, 32, &capacity) || capacity.block_size != 4096) return false;
  blocks = capacity.blocks;
  if (!read_blocks(1, 1) || !ufs_gpt_header(data, 4096, blocks, &gpt) || gpt.table_blocks > sizeof data / 4096) return false;
  if (!read_blocks(gpt.table_lba, gpt.table_blocks) || !ufs_gpt_table_valid(&gpt, data, sizeof data)) return false;
  const int index = find_partition(&gpt, "ipados-hashes", hashes, &part);
  if (index < 0 || find_partition(&gpt, "ipados-os", apfs, &os) < 0 || find_partition(&gpt, "ipados-systemos", apfs, &system) < 0) return false;
  if (part.last - part.first < hash_blocks(&os) + hash_blocks(&system) + JOURNAL || !ufs_gpt_exclusive(&gpt, data, (uint32_t)index, part.last, 1)) return false;
  place = part.last;
  return place <= UINT32_MAX;
}

static void begin(void) {
  before.enable = host(UFS_REG_IE);
  before.low = host(UFS_REG_UTRLBA);
  before.high = host(UFS_REG_UTRLBAU);
  before.run = host(UFS_REG_UTRLRSR);
  set_host(UFS_REG_IE, 0);   // 只用轮询
  set_queue((uint32_t)(uint64_t)command, (uint32_t)((uint64_t)command >> 32), 1);
}

static void end(void) {
  if (dead) return;
  set_queue(before.low, before.high, before.run);
  set_host(UFS_REG_IE, before.enable);
}

bool storage_stopped(void) { return dead; }
bool storage_unconfirmed(void) { return unconfirmed; }

bool storage_force_stop(void) {
  if (unconfirmed) disable();
#ifndef QEMU_TEST
  if (unconfirmed && powered()) reset();   // Linux 也是开着时钟复位的；时钟关着时，复位以后也无从确认
#endif
  return !unconfirmed;
}

enum choice storage_load(void) {
  if (dead || !adopt()) return CHOICE_NONE;
  begin();
  uint32_t choice = 0;
  if (!find_place()) LOG("storage: no usable ipados-hashes partition");
  else if (read_blocks(place, 1)) {
    choice = record_read(data, (uint32_t)place);
    LOG("storage: block %u says %u", (uint32_t)place, choice);
  }
  ready = choice != 0;
  end();
  return (enum choice)choice;
}

bool storage_save(enum choice choice) {
  if (!ready || dead || (choice != CHOICE_ANDROID && choice != CHOICE_IPADOS)) return false;
  struct ufs_command c;
  begin();
  bool done = false;
  // 再读一次，确认要改写的确实是我们的记录
  if (read_blocks(place, 1) && record_read(data, (uint32_t)place)) {
    record_write(data, (uint32_t)place, choice);
    window = (struct ufs_window){.first = place, .blocks = 1, .block_size = 4096, .lun = 0};
    done = ufs_cmd_write(&c, place, 1, 4096, blocks) && run(&c) == UFS_OK;
    window = (struct ufs_window){0};
    ufs_cmd_synchronize_cache(&c);
    done = done && run(&c) == UFS_OK && read_blocks(place, 1) && record_read(data, (uint32_t)place) == (uint32_t)choice;
  }
  end();
  LOG("storage: saving %u %s", (uint32_t)choice, done ? "done" : "FAILED");
  return done;
}
