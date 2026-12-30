// Storage.c 的电脑端测试，由 run.sh 编译运行：模拟 UFS 控制器的寄存器和一张带分区表的磁盘。
// 看三件事：正常时读写正确；没有把握时一次也不写；控制器不答复时停掉它，并且让菜单知道。
// 编译两次：有 QEMU_TEST 时没有 GCC 和 SMMU，访问它们就算失败；没有时另外模拟这两样。
// 参数是场景的编号；参数是 menu 时，把真的菜单和主流程（Stage.c）接上来，看控制器没有停下时会不会启动安卓
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <PiPei.h>
#include <ResetMark.h>
#include "../../device/package/Gts7lUfs/UfsCore.h"
#include "../stage/Hardware.h"
#include "../stage/Menu.h"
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
// 控制器其实没有停，寄存器却读到别的内容。依次是：都是 0；只有第一次读是 0；只有使能位是 0；都是版本号；
// 像是停了，但是版本号变了；5 毫秒以前都是 0，然后像是停了；
// 以下几种开始像是停了，5 毫秒后：都是 0；又在工作；读了一次以后都是 0；读了三次 0 以后又像是停了；
// 最后一种：写了停用以后时钟关了
static enum { HONEST, ALL_ZERO, FIRST_ZERO, ENABLE_ZERO, ALL_VERSION, OTHER_VERSION, ZERO_SOON,
              ZERO_LATER, BUSY_LATER, DIES_WITHIN, REVIVES_WITHIN, CLOCK_OFF, FAKES } fake;
static int fake_at;                       // 在哪几次停用以后：1 第一次，2 第二次，3 两次都是；4 还没有停用，请求没有答复的时候
static uint64_t since;                    // 上一次停用或复位的时候
static int reads, late;                   // 从那时起读了几次寄存器；5 毫秒以后读了几次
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
// 控制器真的停了，不管寄存器读到什么
static bool halted(void) { return disables && !stop_after; }
static bool faking(void) { return fake && !halted() && (disables ? disables < 3 && fake_at & disables : fake_at == 4 && commands >= hang_at); }

static uint32_t reading(uint32_t offset) {
  if (offset == UFS_REG_UTRLDBR) return halted() ? 0 : doorbell;
  if (offset != UFS_REG_HCE || !disables) return registers[offset / 4];
  if (stop_after > 0) { stop_after--; return 1; }
  return stop_after < 0;
}

static int restarts, sample;
static bool chosen;                       // 重启两次没有生效以后，有人选了安卓
static jmp_buf gave_up;

uint32_t read32(uintptr_t a) {
  if (a == 0x17C10008) return 0;          // 看门狗
  if (a == GCC_UFS && HAS_RESET) return gcc;
  if (a == GCC_UFS + 0x18 && HAS_RESET && faking() && fake == CLOCK_OFF) return 0x80000000;
  if ((a == GCC_UFS + 0x04 || a == GCC_UFS + 0x10 || a == GCC_UFS + 0x18) && HAS_RESET) return 0x80000001;   // 电源和时钟都开着
  if (a >= 0x15000000 && a < 0x15100000 && HAS_RESET) return a == 0x15000000;                               // SMMU 整个不参与
  const uint32_t offset = (uint32_t)(a - UFS_HOST);
  CHECK(offset < sizeof registers && !(gcc & 1) && (!resets || waited - changed >= 1000));   // 复位期间和刚放开时不能访问控制器
  if (resets && helps == RESET_DEAD) return 0;
  if (offset >= sizeof registers) return 0;
  const uint32_t value = reading(offset);
  reads++;
  if (!faking()) return value;
  const bool status = offset == UFS_REG_HCE || offset == UFS_REG_UTRLDBR, soon = waited - since < 5000;
  const uint32_t quiet = status ? 0 : value;       // 停下以后应有的样子
  late += !soon;
  switch (fake) {
    case FIRST_ZERO: return reads == 1 ? 0 : value;
    case ENABLE_ZERO: return offset == UFS_REG_HCE ? 0 : value;
    case ALL_VERSION: return registers[UFS_REG_VER / 4];
    case OTHER_VERSION: return offset == UFS_REG_VER ? value + 0x10 : quiet;
    case ZERO_SOON: return soon ? 0 : quiet;
    case ZERO_LATER: return soon ? quiet : 0;
    case BUSY_LATER: return soon ? quiet : value;
    case DIES_WITHIN: return late < 2 ? quiet : 0;
    case REVIVES_WITHIN: return late > 0 && late < 4 ? 0 : quiet;
    case CLOCK_OFF: CHECK(!HAS_RESET || !disables); return 0;     // 停用时看得到时钟关着，就不应当再访问
    default: return 0;
  }
}
void write32(uintptr_t a, uint32_t value) {
  if (a == GCC_UFS && HAS_RESET) {
    CHECK((value & ~1u) == 0x30 && (value ^ gcc) == 1);        // 只改复位位，先进入，再放开
    CHECK(value & 1 ? disables == 2 : waited - changed >= 200);   // 停用过第二次以后才复位
    if (!(value & 1)) { resets++; if (helps != NOTHING) stop_after = 0; }
    gcc = value;
    changed = since = waited;
    reads = late = 0;
    return;
  }
  if (a == 0x0C264000) {                  // PS_HOLD，在这里总是不起作用；六次以后不再等
    CHECK(!value);
    sample = 0;
    if (++restarts == 6) longjmp(gave_up, 1);
    return;
  }
  const uint32_t offset = (uint32_t)(a - UFS_HOST);
  CHECK(offset < sizeof registers);
  if (offset == UFS_REG_IS) { registers[offset / 4] &= ~value; return; }
  if (offset == UFS_REG_UTRLDBR) { doorbell = value; execute(); return; }
  CHECK(!(HAS_RESET && faking() && fake == CLOCK_OFF));
  if (offset == UFS_REG_HCE && !value) {
    if (++disables == 2 && helps == SECOND_DISABLE) stop_after = 3;
    since = waited;
    reads = late = 0;
  }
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

static void power_on(enum scene n) {
  table(n);
  record_write(disk[LAST], LAST, CHOICE_ANDROID);
  registers[UFS_REG_CAP / 4] = 0x0107001f; registers[UFS_REG_VER / 4] = 0x300; registers[UFS_REG_HCE / 4] = 1; registers[UFS_REG_HCS / 4] = 0x0f;
  registers[UFS_REG_UTRLBA / 4] = 0x12345000; registers[UFS_REG_UTRLRSR / 4] = 1; registers[UFS_REG_IE / 4] = 0x33;
}

// Storage.c 的状态是静态的，每个场景用一个新进程
static int scene(enum scene n) {
  static uint8_t before[sizeof disk];
  power_on(n);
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
  const uint32_t began = now;
  const bool good = storage_force_stop();
  CHECK(now - began < 400);
  CHECK(good == !storage_unconfirmed() && storage_stopped() == (early || late));
  if (!stuck) CHECK(good && disables == before_force && !resets);   // 已经确认过，不再碰它
  else {
    CHECK(good == (helps == SECOND_DISABLE || (HAS_RESET && helps == RESET)) && disables == 2);
    CHECK(resets == (HAS_RESET && helps != SECOND_DISABLE) && gcc == 0x30);
    CHECK(!writes && !memcmp(before, disk, sizeof disk));
  }
  return 0;
}

// 主流程需要的其余部分
RESET_MARK gResetMark;
void MarkResetToRecovery(void) { }
void log_start(void) { }
void watchdog_pet(void) { }
void screen_clear(void) { }
void screen_line(unsigned row, const char *text, bool selected) { (void)row; (void)text; (void)selected; }
void cpu_state(uint64_t *control, uint64_t *level) { *control = *level = 0; }
void clean_range(const void *start, size_t length) { (void)start; (void)length; }
bool keys_start(void) { return true; }
bool keys_read(uint8_t *pressed) {        // 音量上从 Recovery 移到安卓，然后是电源键
  const int at = sample++;
  *pressed = !chosen || restarts != 2 ? 0 : at >= 5 && at < 10 ? BUTTON_UP : at >= 15 && at < 20 ? BUTTON_POWER : 0;
  return true;
}
uint64_t StageMain(const uint64_t *saved);

// 读记录的第二条命令没有答复。不管寄存器读到什么，只有控制器真的停了，才可以把内存交给安卓
static void with_menu(bool starts, int wanted_disables, int wanted_resets) {
  enum { STAGE = 0x1000, ORIGINAL = 0x14c4c000, PATCHED = 0x14000400 };
  static _Alignas(4096) uint8_t kernel[2 * STAGE];
  static const uint64_t saved[31];
  struct image *image = (struct image *)(kernel + STAGE + 8);
  *image = (struct image){.version = 1, .stage = STAGE, .original = ORIGINAL, .patched = PATCHED, .choice = CHOICE_ANDROID, .timeout = 5000, .remember = 2};
  test_image = image;
  *(uint32_t *)kernel = PATCHED;
  power_on(NORMAL);
  hang_at = 2;
  const uint64_t target = setjmp(gave_up) ? 0 : StageMain(saved);
  CHECK(!target || halted());
  CHECK(target == (starts ? (uint64_t)kernel : 0) && *(uint32_t *)kernel == (starts ? ORIGINAL : PATCHED));
  CHECK(restarts == (!starts ? 6 : chosen ? 2 : 0) && disables == wanted_disables && resets == wanted_resets && commands == 2 && !writes);
}

static int menu_scenes, menu_failures;
static void in_child(const char *what, bool starts, int wanted_disables, int wanted_resets) {
  menu_scenes++;
  fflush(stdout);
  const pid_t child = fork();
  if (!child) {
    with_menu(starts, wanted_disables, wanted_resets);
    if (failures) printf("失败：%s，假读数 %d 在第 %d 次停用后，%s，复位%s\n", what, fake, fake_at, chosen ? "按键选安卓" : "倒计时", helps == RESET ? "有效" : "无效");
    fflush(stdout);
    _exit(failures != 0);
  }
  int status;
  menu_failures += child < 0 || waitpid(child, &status, 0) != child || status;
}
static int all_with_menu(void) {
  in_child("正常停下", true, 1, 0);       // 倒计时结束就启动安卓
  stop_after = 20;
  in_child("过一会儿才停下", true, 1, 0);
  stop_after = -1;
  in_child("一直不停", false, 1, 0);
  chosen = true;
  helps = SECOND_DISABLE;
  in_child("第二次停下", true, 2, 0);
  for (int by_key = 0; by_key < 2; by_key++) for (int works = 0; works < 2; works++) for (fake_at = 1; fake_at < 4; fake_at++) for (fake = ALL_ZERO; fake < FAKES; fake++) {
    chosen = by_key;
    helps = works ? RESET : NOTHING;
    // 时钟关着时既不再写停用，也不复位。QEMU 版看不到时钟，照样写
    const bool dark = HAS_RESET && fake == CLOCK_OFF;
    const int again = by_key && !(dark && fake_at & 1), reset = again && HAS_RESET && !dark;
    in_child("没有停下", reset && works, 1 + again, reset);
  }
  fake = CLOCK_OFF;
  fake_at = 4;
  for (int by_key = 0; HAS_RESET && by_key < 2; by_key++) {
    chosen = by_key;
    in_child("时钟先关了", false, 0, 0);    // 写不进去，也就不写
  }
  printf("Storage.c 和 Stage.c%s：%d 个场景，%d 个失败\n", HAS_RESET ? "" : "（QEMU）", menu_scenes, menu_failures);
  return menu_failures != 0;
}

int main(int count, char **arguments) {
  if (count < 2) return printf("%d\n", SCENES) < 0;
  if (!strcmp(arguments[1], "menu")) return all_with_menu();
  const int number = atoi(arguments[1]);
  scene((enum scene)number);
  printf("Storage.c%s 场景 %d：%d 项检查，%d 项失败\n", HAS_RESET ? "" : "（QEMU）", number, checks, failures);
  return failures != 0;
}
