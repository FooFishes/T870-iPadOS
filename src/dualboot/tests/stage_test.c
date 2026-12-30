// Stage.c 的电脑端测试，由 run.sh 编译运行。内存地址与真机相同（所以不能用 AddressSanitizer），硬件部分在这里模拟。
// 主要看失败的情形：不管准备 iPadOS 的哪一步出错，安卓的内核头、设备树和 ramdisk 都要和引导器交来时一样
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <PiPei.h>
#include <BootInputs.h>
#include <ResetMark.h>
#include "../stage/Menu.h"
#include "../stage/Stage.h"
#include "tree.h"

static int checks, failures;
static const char *scene = "";
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("失败 %s:%d  %s  %s\n", __FILE__, __LINE__, scene, #x); } } while (0)

uint64_t StageMain(const uint64_t *saved);
uint64_t StageRescue(uint64_t syndrome, uint64_t link, uint64_t address);

// 真机的位置：内核、设备树、ramdisk
#define KERNEL 0xA0180000ull
#define TREE 0xAFD38000ull
#define RAMDISK 0xAFF39000ull
#define RAMDISK_END 0xAFFFEB42ull
enum { STAGE = 0x200000, FIRMWARE = 0x220000, PAYLOAD = 0x300000, ROOM = 0x400000, ORIGINAL = 0x14c4c000, PATCHED = 0x14080000 };

const struct image *test_image;
RESET_MARK gResetMark;
static uint8_t tree[4096], ramdisk[RAMDISK_END - RAMDISK];
static uint32_t now, tree_size;
static char log_text[8192];

// 每次模拟的情形
static struct {
  int samples[400];         // 依次读到的按键，-1 是读不到；用完以后一直是 0
  int sample;
  enum choice stored, saved;
  bool stop_on_load, stop_on_save, stopped;
  bool busy;                // 停掉以后没有确认
  bool yields;              // 再停一次或复位以后确认停下
  int forced;               // 这样做了几次
  bool blocked;             // 显示过安卓不能启动
  bool offered, android;    // 菜单里列出过 iPadOS、安卓
  bool marks;               // “下次进 recovery”的标记写得成
  int resets_after, reset;  // 第几次请求重启才有效，0 表示一直无效；已经请求了几次
  int presses;              // 几次请求以后有人按下电源键，0 表示没有人
  uint32_t release;         // 那时在菜单里先按的键
  int fault;                // 第几次写回缓存时出现异常，0 表示没有
  int cleaned;
} h;
static jmp_buf fault, restarted;
// 从第 at 次采样起按下再松开
static void press(int at, int key) { for (int i = 0; i < 5; i++) h.samples[at + i] = key; }

// 缓存的模型。选择程序运行时缓存关闭，直接读写内存；引导器写过的内容却可能还只在缓存里，内存里是旧的。
// 没有写回的行不知道什么时候会自己写回，最坏是在交出控制权以后，把选择程序写的内容盖掉。
// 所以读之前没有写回会读到垃圾，写之前没有写回则会丢掉写的内容，两种错误在这里都会表现为检查失败
#define MEMORY 0xA0000000ull
enum { MEMORY_SIZE = 0x10000000, CACHE_LINE = 64 };
static uint8_t *cache, dirty[MEMORY_SIZE / CACHE_LINE];
static uint32_t *cached(uint64_t address) { return (uint32_t *)(cache + (address - MEMORY)); }
static void write_back(uint64_t from, uint64_t to) {
  for (uint64_t line = (from - MEMORY) / CACHE_LINE; line <= (to - 1 - MEMORY) / CACHE_LINE; line++) {
    if (!dirty[line]) continue;
    memcpy((void *)(MEMORY + line * CACHE_LINE), cache + line * CACHE_LINE, CACHE_LINE);
    dirty[line] = 0;
  }
}
// 刚写好的内容只留在缓存里，内存里换成垃圾
static void keep_in_cache(uint64_t from, uint64_t length) {
  const uint64_t line = (from - MEMORY) / CACHE_LINE, lines = (length + CACHE_LINE - 1) / CACHE_LINE;
  memcpy(cache + line * CACHE_LINE, (void *)(MEMORY + line * CACHE_LINE), lines * CACHE_LINE);
  memset((void *)(MEMORY + line * CACHE_LINE), 0xDB, lines * CACHE_LINE);
  memset(dirty + line, 1, lines);
}

void log_start(void) { log_text[0] = 0; }
void log_print(const char *format, ...) {
  va_list list;
  va_start(list, format);
  const size_t used = strlen(log_text);
  vsnprintf(log_text + used, sizeof log_text - used, format, list);
  va_end(list);
}
uint32_t milliseconds(void) { return now; }
void delay_us(uint32_t us) { now += us / 1000; }
void watchdog_pet(void) { }
void cpu_state(uint64_t *control, uint64_t *level) { *control = 0; *level = 4; }
void clean_range(const void *start, size_t length) {
  if (++h.cleaned == h.fault) longjmp(fault, 1);
  write_back((uint64_t)start, (uint64_t)start + length);
}
bool keys_start(void) { return true; }
bool keys_read(uint8_t *pressed) {
  const int value = h.sample < 400 ? h.samples[h.sample++] : 0;
  if (value < 0) return false;
  *pressed = (uint8_t)value;
  return true;
}
void screen_clear(void) { }
void screen_line(unsigned row, const char *text, bool selected) {
  (void)selected;
  CHECK(strlen(text) <= 30);
  h.offered |= row == 2 && !strcmp(text, "iPadOS");
  h.android |= row >= 2 && row <= 4 && !strcmp(text, "Android");
  h.blocked |= row == 0 && !strcmp(text, "Still busy: Android blocked");
}
bool storage_stopped(void) { return h.stopped; }
bool storage_unconfirmed(void) { return h.stopped && h.busy; }
bool storage_force_stop(void) { h.forced++; h.busy &= !h.yields; return !h.busy; }
enum choice storage_load(void) { if (h.stop_on_load) { h.stopped = true; return CHOICE_NONE; } return h.stored; }
bool storage_save(enum choice choice) { if (h.stop_on_save) { h.stopped = true; return false; } h.saved = choice; return true; }
void MarkResetToRecovery(void) { gResetMark.SpareWritten = gResetMark.HardReset = h.marks; }
uint32_t read32(uintptr_t address) { (void)address; return 0; }
void write32(uintptr_t address, uint32_t value) {
  if (address != 0x0C264000 || value) return;     // PS_HOLD
  h.reset++;
  if (h.reset == h.resets_after || h.reset == 50) longjmp(restarted, 1);   // 50 次还在重试，就不再等了
  if (h.reset == h.presses) { h.sample = 0; memset(h.samples, 0, sizeof h.samples); press(5, h.release); press(15, BUTTON_POWER); }
}

static uint32_t *word(uint64_t address) { return (uint32_t *)address; }

// 引导器交来时的样子
static void start(enum choice standard, uint32_t remember, uint32_t payload) {
  static struct image image;
  image = (struct image){.version = 1, .stage = STAGE, .original = ORIGINAL, .patched = PATCHED, .firmware = FIRMWARE, .firmware_size = 4096,
                         .payload = PAYLOAD, .payload_size = payload, .choice = standard, .timeout = 5000, .remember = remember, .android_room = 0x3000000};
  memcpy((void *)(KERNEL + STAGE + 8), &image, sizeof image);
  test_image = (const struct image *)(KERNEL + STAGE + 8);
  *word(KERNEL) = PATCHED;
  *word(KERNEL + 16) = 0x3400000;
  for (uint32_t i = 0; i < ROOM; i++) ((uint8_t *)(KERNEL + PAYLOAD))[i] = (uint8_t)(i * 7 + 1);
  memset((void *)BOOT_INPUTS_BASE, 0xEE, ROOM);
  memcpy((void *)TREE, tree, tree_size);
  memcpy((void *)RAMDISK, ramdisk, sizeof ramdisk);
  memset(&h, 0, sizeof h);
  memset(dirty, 0, sizeof dirty);
  keep_in_cache(KERNEL, CACHE_LINE);
  keep_in_cache(KERNEL + PAYLOAD, ROOM);
  keep_in_cache(BOOT_INPUTS_BASE, ROOM);
  keep_in_cache(TREE, sizeof tree);
}

static uint64_t enter(void) {
  const uint64_t saved[31] = {TREE};
  if (setjmp(fault)) return StageRescue(0x96000010, 0, 0);
  if (setjmp(restarted)) return 0;
  return StageMain(saved);
}
static uint64_t run(void) {
  const uint64_t to = enter();
  write_back(MEMORY, MEMORY + MEMORY_SIZE);   // 剩下的行这时才写回
  return to;
}

static bool untouched(void) { return !memcmp((void *)TREE, tree, tree_size) && !memcmp((void *)RAMDISK, ramdisk, sizeof ramdisk); }
static bool android(uint64_t target) { return target == KERNEL && *word(KERNEL) == ORIGINAL && *word(KERNEL + 16) == 0x3000000 && untouched(); }
static bool ipados(uint64_t target, uint32_t payload) {
  uint8_t wanted[4096];
  make_tree(wanted, BOOT_INPUTS_BASE, BOOT_INPUTS_BASE + payload, 8);
  return target == KERNEL + FIRMWARE && !memcmp((void *)TREE, wanted, tree_size) && !memcmp((void *)BOOT_INPUTS_BASE, (void *)(KERNEL + PAYLOAD), payload) &&
         !memcmp((void *)RAMDISK, ramdisk, sizeof ramdisk);
}

int main(void) {
  const int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
  cache = mmap(NULL, MEMORY_SIZE, PROT_READ | PROT_WRITE, flags, -1, 0);
  if (cache == MAP_FAILED || mmap((void *)MEMORY, MEMORY_SIZE, PROT_READ | PROT_WRITE, flags | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED) { perror("mmap"); return 1; }
  tree_size = make_tree(tree, RAMDISK, RAMDISK_END, 8);
  for (size_t i = 0; i < sizeof ramdisk; i++) ramdisk[i] = (uint8_t)(i * 13);
  enum { SIZE = 0x200008 };     // 不是 16 的倍数，与现在的日用镜像一样

  scene = "倒计时进安卓";
  start(CHOICE_ANDROID, 0, SIZE);
  CHECK(android(run()));
  scene = "倒计时进 iPadOS";
  start(CHOICE_IPADOS, 0, SIZE);
  CHECK(ipados(run(), SIZE));
  scene = "按键选 iPadOS";
  start(CHOICE_ANDROID, 0, SIZE);
  press(5, BUTTON_UP); press(15, BUTTON_POWER);
  CHECK(ipados(run(), SIZE) && strstr(log_text, "iPadOS by key") && h.offered);

  scene = "一直按着电源键，有时读不到";
  start(CHOICE_IPADOS, 0, SIZE);
  for (int i = 0; i < 400; i++) h.samples[i] = i % 7 == 2 || i % 7 == 3 ? -1 : BUTTON_POWER;
  CHECK(ipados(run(), SIZE) && strstr(log_text, "by timeout") && strstr(log_text, "key reads failed"));
  scene = "完全读不到按键";
  start(CHOICE_ANDROID, 0, SIZE);
  for (int i = 0; i < 400; i++) h.samples[i] = -1;
  CHECK(android(run()) && now > 5000);

  scene = "记录说 iPadOS";
  start(CHOICE_ANDROID, 1, SIZE);
  h.stored = CHOICE_IPADOS;
  CHECK(ipados(run(), SIZE));
  scene = "读记录时控制器停掉，默认是 iPadOS";
  start(CHOICE_IPADOS, 1, SIZE);
  h.stop_on_load = true;
  CHECK(android(run()) && !h.offered);
  // 安卓上面不再是 iPadOS，往上移是 Recovery。这里重启不了，最后还是启动安卓
  start(CHOICE_IPADOS, 1, SIZE);
  h.stop_on_load = true;
  press(5, BUTTON_UP); press(15, BUTTON_POWER);
  CHECK(android(run()) && !h.offered && strstr(log_text, "Recovery (TWRP) by key"));

  // 控制器没有确认停下：先重启，芯片复位以前哪个系统都不自动启动
  const char *how[] = {"读记录时没有确认停下", "保存时没有确认停下"};
  for (int saving = 0; saving < 2; saving++) for (int marks = 0; marks < 2; marks++) {
#define BUSY(times) do { \
    start(CHOICE_IPADOS, 2, SIZE); \
    h.stored = CHOICE_IPADOS; h.busy = true; h.marks = marks; h.resets_after = times; \
    if (saving) { h.stop_on_save = true; press(5, BUTTON_DOWN); press(15, BUTTON_POWER); } else h.stop_on_load = true; \
  } while (0)
    scene = how[saving];                             // 没有人按键。标记写不成也重启：要紧的是复位
    BUSY(1);
    CHECK(!run() && h.reset == 1 && *word(KERNEL) == PATCHED && untouched() && (saving || (!h.offered && !h.android)));
    BUSY(3);                                         // 重启没有生效：倒计时结束只会再试，不会启动安卓
    CHECK(!run() && h.reset == 3 && *word(KERNEL) == PATCHED && untouched());
    CHECK(strstr(log_text, "Recovery (TWRP) by timeout") && !strstr(log_text, "Android by timeout"));
    BUSY(0);
    const uint32_t began = now;
    CHECK(!run() && h.reset == 50 && *word(KERNEL) == PATCHED && now - began < 50 * (5000 + 2000 + 100) && !h.forced);   // 一直重试，每次约 7 秒
    BUSY(0);                                         // 重启过、没有生效，这时有人按键选了安卓：控制器停下了才启动
    h.presses = 2; h.release = BUTTON_UP; h.yields = true;
    CHECK(android(run()) && h.reset == 2 && h.forced == 1 && strstr(log_text, "Android by key") && !h.blocked);
    BUSY(0);                                         // 控制器还是不停：选了安卓也不启动，说明原因，然后接着重试
    h.presses = 2; h.release = BUTTON_UP;
    CHECK(!run() && h.reset == 50 && h.forced == 1 && *word(KERNEL) == PATCHED && untouched() && strstr(log_text, "Android by key") && h.blocked);
    BUSY(0);                                         // 按的是电源键，高亮的是 Recovery：再重启一次
    h.presses = 1; h.release = 0;
    CHECK(!run() && h.reset == 50 && strstr(log_text, "Recovery (TWRP) by key"));
  }
  scene = "第一次菜单里按了各种键，也选不到安卓";
  start(CHOICE_ANDROID, 1, SIZE);
  h.stop_on_load = h.busy = true; h.resets_after = 1;
  press(5, BUTTON_UP); press(15, BUTTON_DOWN); press(25, BUTTON_POWER);
  CHECK(!run() && h.reset == 1 && !h.offered && !h.android && *word(KERNEL) == PATCHED);
  scene = "平时重启失败过，后来保存时没有确认停下：不能沿用上一次的失败";
  start(CHOICE_IPADOS, 2, SIZE);
  h.stored = CHOICE_IPADOS; h.stop_on_save = h.busy = true; h.resets_after = 1;
  press(5, BUTTON_DOWN); press(15, BUTTON_DOWN); press(25, BUTTON_POWER);     // Recovery：标记写不成，不重启
  press(45, BUTTON_UP); press(55, BUTTON_DOWN); press(65, BUTTON_POWER);       // 然后是安卓
  CHECK(!run() && h.reset == 1 && strstr(log_text, "Android by key") && *word(KERNEL) == PATCHED && !h.forced);
  scene = "没有确认停下时出现异常";
  start(CHOICE_IPADOS, 1, SIZE);
  h.stopped = h.busy = true; h.resets_after = 2;
  if (!setjmp(restarted)) StageRescue(0, 0, 0);
  write_back(MEMORY, MEMORY + MEMORY_SIZE);
  CHECK(h.reset == 2 && *word(KERNEL) == PATCHED);

  scene = "选了另一个系统，保存";
  start(CHOICE_ANDROID, 2, SIZE);
  h.stored = CHOICE_ANDROID;
  press(5, BUTTON_UP); press(15, BUTTON_POWER);
  CHECK(ipados(run(), SIZE) && h.saved == CHOICE_IPADOS);
  scene = "保存时控制器停掉";
  start(CHOICE_ANDROID, 2, SIZE);
  h.stored = CHOICE_ANDROID; h.stop_on_save = true;
  press(5, BUTTON_UP); press(15, BUTTON_POWER);
  CHECK(android(run()) && h.saved == CHOICE_NONE);
  scene = "iPadOS 不能启动时不保存";
  start(CHOICE_ANDROID, 2, SIZE);
  h.stored = CHOICE_ANDROID;
  *cached(TREE) = 0;
  press(5, BUTTON_UP); press(15, BUTTON_POWER);
  CHECK(run() == KERNEL && h.saved == CHOICE_NONE && strstr(log_text, "does not fit"));

  scene = "各种长度都正好复制完";
  for (uint32_t size = SIZE - 20; size < SIZE + 20; size++) {
    start(CHOICE_IPADOS, 0, size);
    const uint64_t to = run();
    CHECK(ipados(to, size));
    bool clean = true;
    for (uint32_t i = size; i < size + 64; i++) clean &= ((uint8_t *)BOOT_INPUTS_BASE)[i] == 0xEE;
    CHECK(clean);
  }
  scene = "原来的 ramdisk 正好在要用的地方";
  const uint32_t whole = tree_size;
  tree_size = make_tree(tree, BOOT_INPUTS_BASE + SIZE - 1, BOOT_INPUTS_BASE + SIZE + 4096, 8);
  start(CHOICE_IPADOS, 0, SIZE);
  CHECK(android(run()) && ((uint8_t *)BOOT_INPUTS_BASE)[0] == 0xEE);
  tree_size = make_tree(tree, RAMDISK, RAMDISK_END, 8);
  CHECK(tree_size == whole);

  // 每一次写回缓存都是一个可能出错的位置：在那里引发异常，应当完整地回到安卓
  scene = "途中出现异常";
  start(CHOICE_IPADOS, 0, SIZE);
  run();
  const int steps = h.cleaned;
  CHECK(steps >= 6);
  for (int i = 1; i <= steps; i++) {
    start(CHOICE_IPADOS, 0, SIZE);
    h.fault = i;
    CHECK(android(run()) && strstr(log_text, "starting Android"));
  }
  // 设备树已经改好、还没有跳走
  start(CHOICE_IPADOS, 0, SIZE);
  CHECK(ipados(run(), SIZE) && android(StageRescue(0, 0, 0)));
  printf("Stage.c：%d 项检查，%d 项失败\n", checks, failures);
  return failures != 0;
}
