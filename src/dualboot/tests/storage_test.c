// Storage.c 的电脑端测试，由 run.sh 编译运行：模拟 UFS 控制器的寄存器和一张带分区表的磁盘。
// 看三件事：正常时读写正确；没有把握时一次也不写；控制器不答复时停掉它，并且让菜单知道。
// 编译两次：有 QEMU_TEST 时没有 GCC 和 SMMU，访问它们就算失败；没有时另外模拟这两样
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../device/package/Gts7lUfs/UfsCore.h"
#include "../stage/Hardware.h"
#include "../stage/Record.h"
#include "../stage/Stage.h"

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("失败 %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)

// ipados-os 有 129 块，校验数据占 2 + 1 块；ipados-systemos 有 128 块，占 1 + 1 块。
// 再加 64 块日志和 1 块记录，ipados-hashes 至少要 70 块
enum { BLOCKS = 1024, FIRST = 300, LAST = 700, LEAST = 70 };
static uint8_t disk[BLOCKS][4096];
static uint32_t now, registers[0x100], doorbell;
static int commands, writes, hang_at;     // hang_at：第几条命令起不再答复
static int stop_after = 0;                // 写了停用以后，第几次读使能位才是 0；-1 表示一直不停
static int disables;                      // 写了几次停用
static enum { NOTHING, SECOND_DISABLE, RESET, RESET_DEAD } helps;   // 一直不停时，什么能让它停下。RESET_DEAD：复位以后寄存器全读成 0
static uint64_t waited, changed;          // 一共等了多少微秒；上一次写复位位的时候
static uint32_t gcc = 0x30;               // 复位寄存器，别的位要保持原样
static int resets;
static enum { SILENT, FATAL_ERROR, NO_RESULT } way;   // 到了 hang_at 怎样出错：不答复；结果正常，同时报告致命错误；清掉请求位，却没有写回结果

const struct image *test_image;
uint32_t milliseconds(void) { return now++; }
void delay_us(uint32_t us) { now += us / 1000; waited += us; }
void log_print(const char *format, ...) { (void)format; }

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put_be32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (24 - 8 * i)); }

static void execute(void) {
  uint64_t at;
  CHECK(storage_unconfirmed());                     // 请求发出以后，确认做完之前
  if (++commands >= hang_at && hang_at) {           // 请求位一直不清
    if (way == NO_RESULT) doorbell = 0;
    if (way != FATAL_ERROR) return;
    registers[UFS_REG_IS / 4] |= 1u << 16;
  }
  at = (uint64_t)registers[UFS_REG_UTRLBAU / 4] << 32 | registers[UFS_REG_UTRLBA / 4];
  uint8_t *page = (uint8_t *)at, *request = page + UFS_REQUEST_OFFSET, *answer = page + UFS_RESPONSE_OFFSET, *cdb = request + 16;
  memcpy(&at, page + UFS_PRDT_OFFSET, 8);
  uint8_t *memory = (uint8_t *)at;
  const uint32_t length = be32(request + 12);
  uint64_t lba = be32(cdb + 2);
  if (cdb[0] == 0x88 || cdb[0] == 0x8a) lba = (uint64_t)be32(cdb + 2) << 32 | be32(cdb + 6);
  switch (cdb[0]) {
    case 0x9e:                 // READ CAPACITY (16)
      memset(memory, 0, length);
      put_be32(memory + 4, BLOCKS - 1);
      put_be32(memory + 8, 4096);
      break;
    case 0x28: case 0x88: memcpy(memory, disk[lba], length); break;
    case 0x2a: case 0x8a: writes++; memcpy(disk[lba], memory, length); break;
    default: break;            // SYNCHRONIZE CACHE
  }
  memset(answer, 0, UFS_RESPONSE_SIZE);
  answer[0] = 0x21; answer[2] = request[2]; answer[3] = request[3];
  page[8] = 0;
  doorbell = 0;
}

#define GCC_UFS 0x00177000
#ifdef QEMU_TEST
enum { HAS_RESET = 0 };
#else
enum { HAS_RESET = 1 };
#endif
uint32_t read32(uintptr_t a) {
  if (a == GCC_UFS && HAS_RESET) return gcc;
  if ((a == GCC_UFS + 0x04 || a == GCC_UFS + 0x10 || a == GCC_UFS + 0x18) && HAS_RESET) return 0x80000001;   // 电源和时钟都开着
  if (a >= 0x15000000 && a < 0x15100000 && HAS_RESET) return a == 0x15000000;                               // SMMU 整个不参与
  const uint32_t offset = (uint32_t)(a - UFS_HOST);
  CHECK(offset < sizeof registers && !(gcc & 1) && (!resets || waited - changed >= 1000));   // 复位期间和刚放开时不能访问控制器
  if (resets && helps == RESET_DEAD) return 0;
  if (offset == UFS_REG_UTRLDBR) return doorbell;
  if (offset == UFS_REG_HCE && disables) return stop_after > 0 ? (uint32_t)stop_after-- : stop_after < 0;
  return offset < sizeof registers ? registers[offset / 4] : 0;
}
void write32(uintptr_t a, uint32_t value) {
  if (a == GCC_UFS && HAS_RESET) {
    CHECK((value & ~1u) == 0x30 && (value ^ gcc) == 1);        // 只改复位位，先进入，再放开
    CHECK(value & 1 ? disables == 2 : waited - changed >= 200);   // 停用过第二次以后才复位
    if (!(value & 1)) { resets++; if (helps != NOTHING) stop_after = 0; }
    gcc = value;
    changed = waited;
    return;
  }
  const uint32_t offset = (uint32_t)(a - UFS_HOST);
  CHECK(offset < sizeof registers);
  if (offset == UFS_REG_IS) { registers[offset / 4] &= ~value; return; }
  if (offset == UFS_REG_UTRLDBR) { doorbell = value; execute(); return; }
  if (offset == UFS_REG_HCE && !value && ++disables == 2 && helps == SECOND_DISABLE) stop_after = 3;
  registers[offset / 4] = value;
}

static struct ufs_snapshot snapshot(void) {
  return (struct ufs_snapshot){.cap = registers[UFS_REG_CAP / 4], .version = registers[UFS_REG_VER / 4], .hce = registers[UFS_REG_HCE / 4],
                               .hcs = registers[UFS_REG_HCS / 4], .doorbell = 0, .task_doorbell = 0};
}

static const uint8_t hashes[16] = {0x0a, 0x2d, 0x0f, 0x5b, 0x0e, 0x6f, 0x57, 0x4c, 0x9e, 0x0b, 0x67, 0x74, 0x37, 0x6c, 0x68, 0x73};
static const uint8_t apfs[16] = {0xef, 0x57, 0x34, 0x7c, 0, 0, 0xaa, 0x11, 0xaa, 0x11, 0, 0x30, 0x65, 0x43, 0xec, 0xac};

static void put_partition(unsigned index, const char *name, const uint8_t *type, uint64_t first, uint64_t last) {
  uint8_t *entry = disk[2] + 128 * index;
  const uint64_t span[2] = {first, last};
  memset(entry, 0, 128);
  memcpy(entry, type, 16);
  memcpy(entry + 32, span, 16);
  for (unsigned i = 0; name[i]; i++) entry[56 + 2 * i] = (uint8_t)name[i];
}

static void put_header(void) {
  uint8_t *head = disk[1];
  const uint64_t wide[3] = {1, BLOCKS - 1, 6}, usable = BLOCKS - 6, two = 2;
  const uint32_t version = 0x10000, size = 92, count = 128, crc = ufs_crc32(disk[2], 128 * 128);
  memcpy(head, "EFI PART", 8);
  memcpy(head + 8, &version, 4); memcpy(head + 12, &size, 4);
  memcpy(head + 24, wide, 24); memcpy(head + 48, &usable, 8); memcpy(head + 72, &two, 8);
  memcpy(head + 80, &count, 4); memcpy(head + 84, &count, 4); memcpy(head + 88, &crc, 4);
  const uint32_t own = ufs_crc32(head, 92);
  memcpy(head + 16, &own, 4);
}

enum scene {
  NORMAL, NO_RECORD, EXTRA_CONTENT, SAVE_HANGS, LOAD_HANGS_1, LOAD_HANGS_2, LOAD_HANGS_3, LOAD_HANGS_4,   // 依次是读容量、分区表头、分区表、记录
  NEVER_STOPS, SAVE_NEVER_STOPS, STOPS_LATE, FATAL, UNFINISHED, UNFINISHED_NEVER_STOPS, SAVE_UNFINISHED,
  STOPS_SECOND_TIME, NOTHING_HELPS, RESET_KILLS_BUS,
  JUST_ENOUGH, TOO_SMALL, WRONG_TYPE, TWICE, TWICE_OUTSIDE, OVERLAP, NO_OS, WRONG_SYSTEM_TYPE, SCENES
};

static void table(enum scene n) {
  static const uint8_t other[16] = {0x5a, 1, 2, 3};
  memset(disk, 0, sizeof disk);
  put_partition(0, "userdata", other, n == OVERLAP ? LAST : 800, 900);
  if (n != NO_OS) put_partition(1, "ipados-os", apfs, 10, 138);
  put_partition(2, "ipados-systemos", n == WRONG_SYSTEM_TYPE ? other : apfs, 139, 266);
  put_partition(3, "ipados-hashes", n == WRONG_TYPE ? other : hashes, n == JUST_ENOUGH ? LAST + 1 - LEAST : n == TOO_SMALL ? LAST + 2 - LEAST : FIRST, LAST);
  if (n == TWICE) put_partition(4, "ipados-hashes", hashes, 920, 1010);
  if (n == TWICE_OUTSIDE) put_partition(4, "ipados-hashes", hashes, 920, BLOCKS + 10);
  put_header();
}

// Storage.c 的状态是静态的，每个场景用一个新进程
static int scene(enum scene n) {
  static uint8_t before[sizeof disk];
  table(n);
  record_write(disk[LAST], LAST, CHOICE_ANDROID);
  registers[UFS_REG_CAP / 4] = 0x0107001f; registers[UFS_REG_VER / 4] = 0x300; registers[UFS_REG_HCE / 4] = 1; registers[UFS_REG_HCS / 4] = 0x0f;
  registers[UFS_REG_UTRLBA / 4] = 0x12345000; registers[UFS_REG_UTRLRSR / 4] = 1; registers[UFS_REG_IE / 4] = 0x33;
  struct ufs_snapshot s = snapshot();
  CHECK(ufs_check_host(&s) == UFS_ADOPT_OK);
  if (n == NO_RECORD) memset(disk[LAST], 0, 4096);
  if (n == EXTRA_CONTENT) disk[LAST][512] = 1;               // 头部对，后面有别的内容
  const bool late = n == SAVE_HANGS || n == SAVE_NEVER_STOPS || n == SAVE_UNFINISHED;   // 读取正常，保存途中才出问题
  if (n >= LOAD_HANGS_1 && n <= LOAD_HANGS_4) hang_at = n - LOAD_HANGS_1 + 1;
  if (n >= NEVER_STOPS && n <= RESET_KILLS_BUS && !late) hang_at = 2;
  stop_after = n == NEVER_STOPS || n == SAVE_NEVER_STOPS || n == UNFINISHED_NEVER_STOPS || (n >= STOPS_SECOND_TIME && n <= RESET_KILLS_BUS) ? -1 : n == STOPS_LATE ? 20 : 0;
  helps = n == STOPS_SECOND_TIME ? SECOND_DISABLE : n == NOTHING_HELPS ? NOTHING : n == RESET_KILLS_BUS ? RESET_DEAD : RESET;
  way = n == FATAL ? FATAL_ERROR : n >= UNFINISHED && n <= SAVE_UNFINISHED ? NO_RESULT : SILENT;
  memcpy(before, disk, sizeof disk);
  const enum choice stored = storage_load();
  if (n == NORMAL || n == JUST_ENOUGH) {   // 读到，改写，只动这一块，寄存器恢复原样
    CHECK(stored == CHOICE_ANDROID && !storage_stopped() && !storage_unconfirmed());
    CHECK(storage_save(CHOICE_IPADOS) && writes == 1 && record_read(disk[LAST], LAST) == CHOICE_IPADOS);
    CHECK(!memcmp(before, disk, LAST * 4096) && !memcmp(before + (LAST + 1) * 4096, disk[LAST + 1], (BLOCKS - LAST - 1) * 4096));
    CHECK(registers[UFS_REG_UTRLBA / 4] == 0x12345000 && registers[UFS_REG_UTRLRSR / 4] == 1 && registers[UFS_REG_IE / 4] == 0x33 && !disables);
    CHECK(storage_force_stop() && !disables && !resets);       // 没有出过错，不碰它
    return 0;
  }
  const bool early = hang_at != 0;
  CHECK(stored == (late ? CHOICE_ANDROID : CHOICE_NONE) && storage_stopped() == early && disables == early);
  if (late) hang_at = commands + 2;                          // 写命令发出去以后
  CHECK(!storage_save(CHOICE_IPADOS) && storage_stopped() == (early || late));
  CHECK(!writes && !memcmp(before, disk, sizeof disk));
  const bool stuck = stop_after < 0;
  CHECK(storage_unconfirmed() == stuck && !resets);            // 复位只在 storage_force_stop 里做
  if (early || late) {                                       // 在这种状态下，iPadOS 的驱动也会拒绝接管
    s = snapshot();
    CHECK(ufs_check_host(&s) != UFS_ADOPT_OK);
    const int sent = commands;
    CHECK(storage_load() == CHOICE_NONE && !storage_save(CHOICE_ANDROID) && commands == sent);   // 停掉以后不再碰它
  } else CHECK(registers[UFS_REG_UTRLBA / 4] == 0x12345000 && registers[UFS_REG_UTRLRSR / 4] == 1 && registers[UFS_REG_IE / 4] == 0x33);
  const int before_force = disables;
  const bool good = storage_force_stop();
  CHECK(good == !storage_unconfirmed() && storage_stopped() == (early || late));
  if (!stuck) CHECK(good && disables == before_force && !resets);   // 已经确认过，不再碰它
  else {
    CHECK(good == (helps == SECOND_DISABLE || (HAS_RESET && helps == RESET)) && disables == 2);
    CHECK(resets == (HAS_RESET && helps != SECOND_DISABLE) && gcc == 0x30);
    CHECK(!writes && !memcmp(before, disk, sizeof disk));
  }
  return 0;
}

int main(int count, char **arguments) {
  if (count < 2) return printf("%d\n", SCENES) < 0;
  const int number = atoi(arguments[1]);
  scene((enum scene)number);
  printf("Storage.c%s 场景 %d：%d 项检查，%d 项失败\n", HAS_RESET ? "" : "（QEMU）", number, checks, failures);
  return failures != 0;
}
