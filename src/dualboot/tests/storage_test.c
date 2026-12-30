// Storage.c 的电脑端测试，由 run.sh 编译运行：模拟 UFS 控制器的寄存器和一张带分区表的磁盘。
// 看三件事：正常时读写正确；没有把握时一次也不写；控制器不答复时停掉它，并且让菜单知道
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../device/package/Gts7lUfs/UfsCore.h"
#include "../stage/Hardware.h"
#include "../stage/Record.h"
#include "../stage/Stage.h"

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("失败 %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)

enum { BLOCKS = 512, FIRST = 100, LAST = 400 };
static uint8_t disk[BLOCKS][4096];
static uint32_t now, registers[0x100], doorbell;
static int commands, writes, hang_at;     // hang_at：第几条命令起不再答复
static bool disabled;

const struct image *test_image;
uint32_t milliseconds(void) { return now++; }
void delay_us(uint32_t us) { now += us / 1000; }
void log_print(const char *format, ...) { (void)format; }

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put_be32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (24 - 8 * i)); }

static void execute(void) {
  uint64_t at;
  if (++commands >= hang_at && hang_at) return;     // 请求位一直不清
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

uint32_t read32(uintptr_t a) {
  const uint32_t offset = (uint32_t)(a - UFS_HOST);
  if (offset == UFS_REG_UTRLDBR) return doorbell;
  return offset < sizeof registers ? registers[offset / 4] : 0;
}
void write32(uintptr_t a, uint32_t value) {
  const uint32_t offset = (uint32_t)(a - UFS_HOST);
  CHECK(offset < sizeof registers);
  if (offset == UFS_REG_IS) { registers[offset / 4] &= ~value; return; }
  if (offset == UFS_REG_UTRLDBR) { doorbell = value; execute(); return; }
  if (offset == UFS_REG_HCE && !value) disabled = true;
  registers[offset / 4] = value;
}

static struct ufs_snapshot snapshot(void) {
  return (struct ufs_snapshot){.cap = registers[UFS_REG_CAP / 4], .version = registers[UFS_REG_VER / 4], .hce = registers[UFS_REG_HCE / 4],
                               .hcs = registers[UFS_REG_HCS / 4], .doorbell = 0, .task_doorbell = 0};
}

static void table(void) {
  static const char name[] = "ipados-hashes";
  uint8_t *head = disk[1], *entry = disk[2];
  memset(disk, 0, sizeof disk);
  memset(entry, 0x5a, 16);
  const uint64_t span[2] = {FIRST, LAST};
  memcpy(entry + 32, span, 16);
  for (unsigned i = 0; i < sizeof name; i++) entry[56 + 2 * i] = (uint8_t)name[i];
  const uint64_t wide[3] = {1, BLOCKS - 1, 6}, usable = BLOCKS - 6, two = 2;
  const uint32_t version = 0x10000, size = 92, count = 128, crc = ufs_crc32(entry, 128 * 128);
  memcpy(head, "EFI PART", 8);
  memcpy(head + 8, &version, 4); memcpy(head + 12, &size, 4);
  memcpy(head + 24, wide, 24); memcpy(head + 48, &usable, 8); memcpy(head + 72, &two, 8);
  memcpy(head + 80, &count, 4); memcpy(head + 84, &count, 4); memcpy(head + 88, &crc, 4);
  const uint32_t own = ufs_crc32(head, 92);
  memcpy(head + 16, &own, 4);
}

// Storage.c 的状态是静态的，每个场景用一个新进程
static int scene(int number) {
  static uint8_t before[sizeof disk];
  table();
  record_write(disk[LAST], LAST, CHOICE_ANDROID);
  registers[UFS_REG_CAP / 4] = 0x0107001f; registers[UFS_REG_VER / 4] = 0x300; registers[UFS_REG_HCE / 4] = 1; registers[UFS_REG_HCS / 4] = 0x0f;
  registers[UFS_REG_UTRLBA / 4] = 0x12345000; registers[UFS_REG_UTRLRSR / 4] = 1; registers[UFS_REG_IE / 4] = 0x33;
  struct ufs_snapshot s = snapshot();
  CHECK(ufs_check_host(&s) == UFS_ADOPT_OK);
  if (number == 1) memset(disk[LAST], 0, 4096);              // 没有记录
  if (number == 2) disk[LAST][512] = 1;                      // 头部对，后面有别的内容
  if (number >= 4) hang_at = number - 3;                     // 4 到 7：读容量、分区表头、分区表、记录
  memcpy(before, disk, sizeof disk);
  const enum choice stored = storage_load();
  if (number >= 1) {
    CHECK(stored == (number == 3 ? CHOICE_ANDROID : CHOICE_NONE) && storage_stopped() == (number >= 4) && disabled == (number >= 4));
    if (number == 3) hang_at = commands + 2;                 // 保存途中停止答复：写命令发出去以后
    CHECK(!storage_save(CHOICE_IPADOS) && storage_stopped() == (number >= 3));
    CHECK(!writes && !memcmp(before, disk, sizeof disk));
    if (number >= 3) {                                       // 在这种状态下，iPadOS 的驱动也会拒绝接管
      s = snapshot();
      CHECK(ufs_check_host(&s) != UFS_ADOPT_OK);
      const int sent = commands;
      CHECK(storage_load() == CHOICE_NONE && !storage_save(CHOICE_ANDROID) && commands == sent);   // 停掉以后不再碰它
    }
    return 0;
  }
  // 正常：读到，改写，只动这一块，寄存器恢复原样
  CHECK(stored == CHOICE_ANDROID && !storage_stopped());
  CHECK(storage_save(CHOICE_IPADOS) && writes == 1 && record_read(disk[LAST], LAST) == CHOICE_IPADOS);
  CHECK(!memcmp(before, disk, LAST * 4096) && !memcmp(before + (LAST + 1) * 4096, disk[LAST + 1], (BLOCKS - LAST - 1) * 4096));
  CHECK(registers[UFS_REG_UTRLBA / 4] == 0x12345000 && registers[UFS_REG_UTRLRSR / 4] == 1 && registers[UFS_REG_IE / 4] == 0x33 && !disabled);
  return 0;
}

int main(int count, char **arguments) {
  const int number = count > 1 ? atoi(arguments[1]) : 0;
  scene(number);
  printf("Storage.c 场景 %d：%d 项检查，%d 项失败\n", number, checks, failures);
  return failures != 0;
}
