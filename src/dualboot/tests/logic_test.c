// Menu.c 和 Record.c 的电脑端测试，由 run.sh 编译运行。参数是一份真实的设备树（可以没有）
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../stage/Menu.h"
#include "../stage/Record.h"
#include "tree.h"

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("失败 %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)

// 从 now 起保持 pressed 这么多毫秒，每 20 毫秒一步。有结果就停下
static enum menu_result hold(struct menu *m, uint8_t pressed, uint32_t *now, uint32_t length) {
  enum menu_result r = MENU_WAIT;
  for (uint32_t end = *now + length; r == MENU_WAIT && *now != end; *now += 20) r = menu_step(m, pressed, *now);
  return r;
}

static void test_menu(uint32_t start) {
  struct menu m;
  uint32_t now = start;
  // 没有人按键：时间到了启动默认项
  menu_start(&m, 3, 1, now, 5000);
  CHECK(menu_seconds(&m, now) == 5);
  CHECK(hold(&m, 0, &now, 4980) == MENU_WAIT && menu_seconds(&m, now) == 1);
  CHECK(hold(&m, 0, &now, 100) == MENU_TIMEOUT && m.selected == 1 && !m.touched);
  // 开机时还按着电源键：不算确认，松开再按才算
  menu_start(&m, 3, 1, now, 5000);
  CHECK(hold(&m, BUTTON_POWER, &now, 1000) == MENU_WAIT && !m.touched);
  CHECK(hold(&m, 0, &now, 100) == MENU_WAIT);
  CHECK(hold(&m, BUTTON_POWER, &now, 100) == MENU_CONFIRMED && m.selected == 1);
  // 一直按着电源键也不会卡住
  menu_start(&m, 3, 1, now, 5000);
  CHECK(hold(&m, BUTTON_POWER, &now, 6000) == MENU_TIMEOUT);
  // 开机时按着音量下：停在菜单，但不移动
  menu_start(&m, 3, 1, now, 5000);
  CHECK(hold(&m, BUTTON_DOWN, &now, 10000) == MENU_WAIT && m.touched && m.selected == 1);
  CHECK(hold(&m, 0, &now, 100) == MENU_WAIT);
  CHECK(hold(&m, BUTTON_DOWN, &now, 100) == MENU_WAIT && m.selected == 2);
  CHECK(hold(&m, 0, &now, 100) == MENU_WAIT && hold(&m, BUTTON_DOWN, &now, 100) == MENU_WAIT && m.selected == 0);
  CHECK(hold(&m, 0, &now, 100) == MENU_WAIT && hold(&m, BUTTON_UP, &now, 100) == MENU_WAIT && m.selected == 2);
  CHECK(hold(&m, 0, &now, 100) == MENU_WAIT && hold(&m, BUTTON_POWER, &now, 100) == MENU_CONFIRMED && m.selected == 2);
  // 移动以后没有确认：一分钟后启动默认项，不是高亮的那一项
  menu_start(&m, 3, 1, now, 5000);
  hold(&m, 0, &now, 100);
  hold(&m, BUTTON_UP, &now, 100);
  CHECK(m.selected == 0);
  CHECK(hold(&m, 0, &now, MENU_IDLE_MS - 500) == MENU_WAIT);
  CHECK(hold(&m, 0, &now, 1000) == MENU_TIMEOUT && m.selected == 1);
  // 只出现一次的读数是抖动
  menu_start(&m, 3, 1, now, 5000);
  hold(&m, 0, &now, 100);
  CHECK(menu_step(&m, BUTTON_POWER, now) == MENU_WAIT && menu_step(&m, 0, now) == MENU_WAIT && menu_step(&m, BUTTON_DOWN, now) == MENU_WAIT);
  CHECK(hold(&m, 0, &now, 100) == MENU_WAIT && m.selected == 1 && !m.touched);
  // 按住音量键再按电源键也能确认
  hold(&m, BUTTON_UP, &now, 100);
  CHECK(hold(&m, BUTTON_UP | BUTTON_POWER, &now, 100) == MENU_CONFIRMED && m.selected == 0);
}

// 读不到按键（这里写成 -1）不等于松开。每 20 毫秒一步，从 now 起依次给出 samples 里的读数
static enum menu_result feed(struct menu *m, uint32_t *now, const int *samples, int count) {
  enum menu_result r = MENU_WAIT;
  for (int i = 0; i < count && r == MENU_WAIT; i++, *now += 20) r = samples[i] < 0 ? menu_tick(m, *now) : menu_step(m, (uint8_t)samples[i], *now);
  return r;
}

static void test_missing_samples(uint32_t start) {
  enum { P = BUTTON_POWER, D = BUTTON_DOWN, N = -1 };
  struct menu m;
  uint32_t now = start;
#define FEED(...) feed(&m, &now, (const int[]){__VA_ARGS__}, (int)(sizeof((const int[]){__VA_ARGS__}) / sizeof(int)))
  // 电源键从开机一直按着，中间有几次读不到：不能当成松开又按下
  menu_start(&m, 3, 1, now, 5000);
  CHECK(FEED(P, P, N, N, P, P, P) == MENU_WAIT);
  CHECK(FEED(N, P, N, P, N, N, N, P, P, P) == MENU_WAIT);
  // 一开始就读不到也一样
  menu_start(&m, 3, 1, now, 5000);
  CHECK(FEED(N, N, N, P, P, P, P) == MENU_WAIT);
  // 真的松开再按下才算确认，中间读不到也不影响
  CHECK(FEED(0, N, 0, N, P, N, P) == MENU_CONFIRMED && m.selected == 1);
  // 按着音量键时读不到：只移动一次
  menu_start(&m, 3, 1, now, 5000);
  CHECK(FEED(0, 0, D, D, N, N, D, D, N, D) == MENU_WAIT && m.selected == 2);
  // 一次也读不到时倒计时照常走完，启动默认项
  menu_start(&m, 3, 1, now, 5000);
  for (int i = 0; i < 249; i++) CHECK(FEED(N) == MENU_WAIT);
  CHECK(FEED(N, N) == MENU_TIMEOUT && m.selected == 1);
  // 两次都读到按下，但隔了很久：可能是两次抖动，不能合成一次按键。紧接着再读到一次才算
  static const uint8_t key[] = {P, D};
  for (unsigned i = 0; i < 2; i++) {
    menu_start(&m, 3, 1, now, 5000);
    CHECK(FEED(0, 0, 0) == MENU_WAIT);
    CHECK(menu_step(&m, key[i], now) == MENU_WAIT);
    CHECK(menu_step(&m, key[i], now += MENU_GAP_MS + 1) == MENU_WAIT && m.selected == 1 && !m.touched);
    CHECK(menu_step(&m, key[i], now += MENU_GAP_MS) == (key[i] == P ? MENU_CONFIRMED : MENU_WAIT) && m.selected == (key[i] == P ? 1 : 2));
    now += 20;
  }
  // 中间一直读不到也一样
  menu_start(&m, 3, 1, now, 5000);
  CHECK(FEED(0, 0, P, N, N, N, N, N, N, P) == MENU_WAIT);
  CHECK(FEED(P) == MENU_CONFIRMED);
  // 松开也要两次相近的读数：很久以后偶然读到一次松开，按着的电源键不会因此变成“又按了一次”
  menu_start(&m, 3, 1, now, 5000);
  CHECK(FEED(P, P, P, 0, N, N, N, N, N, N, 0, P, P, P) == MENU_WAIT);
  // 开机后的第一次读数前面没有别的可以比，单独一次不能当成“松开着”
  menu_start(&m, 3, 1, now, 5000);
  CHECK(FEED(0, P, P, P) == MENU_WAIT);
#undef FEED
}

static void test_record(void) {
  static uint8_t block[RECORD_BLOCK], copy[RECORD_BLOCK];
  CHECK(record_read(block, 36243967) == 0);
  for (uint32_t choice = 1; choice <= 2; choice++) {
    memset(block, 0xa5, sizeof block);
    record_write(block, 36243967, choice);
    CHECK(record_read(block, 36243967) == choice);
    CHECK(record_read(block, 36243966) == 0);         // 放在别处的副本无效
    for (size_t bit = 0; bit < 24 * 8; bit++) {       // 任何一位出错都不认可
      memcpy(copy, block, sizeof copy);
      copy[bit / 8] ^= (uint8_t)(1 << bit % 8);
      CHECK(record_read(copy, 36243967) == 0);
    }
    for (size_t i = 24; i < sizeof block; i++) if (block[i]) { CHECK(!"其余字节应当为 0"); break; }
    for (size_t i = 24; i < sizeof block; i += i < 64 ? 1 : 63) {   // 后面有别的内容，不是我们的记录
      memcpy(copy, block, sizeof copy);
      copy[i] = 1;
      CHECK(record_read(copy, 36243967) == 0);
    }
    memcpy(copy, block, sizeof copy);
    copy[sizeof copy - 1] = 0x80;
    CHECK(record_read(copy, 36243967) == 0);
  }
  record_write(block, 7, 3);
  CHECK(record_read(block, 7) == 0);                  // 3（TWRP）不能作为默认
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static void test_tree(const uint8_t *tree, size_t size) {
  uint8_t *copy = malloc(size);
  struct initrd r, again;
  memcpy(copy, tree, size);
  CHECK(fdt_size(copy) == size);
  CHECK(fdt_find_initrd(copy, size, &r) && !memcmp(copy, tree, size));      // 查找时不改动
  const uint64_t old = r.value[0], end = r.value[1];
  CHECK(old < end && fdt_set_initrd(&r, 0xA8000000, 0xA8CC8348));
  // 只有这两个属性的值变了
  size_t changed = 0, first = 0, last = 0;
  for (size_t i = 0; i < size; i++) if (copy[i] != tree[i]) { if (!changed++) first = i; last = i; }
  CHECK(changed && changed <= 16 && last - first < 64);
  CHECK(fdt_find_initrd(copy, size, &again) && again.value[0] == 0xA8000000 && again.value[1] == 0xA8CC8348);
  // 写回找到时的值，整份设备树恢复原状
  CHECK(fdt_set_initrd(&r, r.value[0], r.value[1]) && !memcmp(copy, tree, size));
  if (r.length[0] == 4) CHECK(!fdt_set_initrd(&r, 1ull << 32, 2ull << 32) && !memcmp(copy, tree, size));
  printf("  设备树 %zu 字节，原来的 ramdisk 在 %#llx，改动 %zu 字节\n", size, (unsigned long long)old, changed);
  // 截断或损坏的设备树：不越界（由 AddressSanitizer 检查）
  for (size_t cut = 0; cut < 400 && cut + 40 < size; cut += 7) {
    uint8_t *part = malloc(size - cut);
    memcpy(part, tree, size - cut);
    CHECK(!cut || !fdt_find_initrd(part, size - cut, &r));
    free(part);
  }
  srand(870);
  for (int round = 0; round < 300; round++) {
    memcpy(copy, tree, size);
    for (int i = 0; i < 20; i++) copy[8 + (size_t)rand() % (round < 150 && size > 72 ? 64 : size - 8)] = (uint8_t)rand();
    if (fdt_find_initrd(copy, size, &r)) fdt_set_initrd(&r, 0xA8000000, 0xA9000000);
  }
  free(copy);
}

// 核对 record.sh 写出的一块：logic_test --record 文件 块号 选择
static int check_file(char **a) {
  static uint8_t block[RECORD_BLOCK], want[RECORD_BLOCK];
  const uint32_t lba = (uint32_t)strtoul(a[1], NULL, 0), choice = (uint32_t)strtoul(a[2], NULL, 0);
  FILE *f = fopen(a[0], "rb");
  if (!f || fseek(f, -(long)sizeof block, SEEK_END) || fread(block, 1, sizeof block, f) != sizeof block) return 1;
  fclose(f);
  record_write(want, lba, choice);
  return record_read(block, lba) != choice || memcmp(block, want, sizeof want);
}

int main(int count, char **arguments) {
  if (count == 5 && !strcmp(arguments[1], "--record")) return check_file(arguments + 2);
  test_menu(1000);
  test_menu(UINT32_MAX - 3000);   // 毫秒数回绕
  test_missing_samples(1000);
  test_missing_samples(UINT32_MAX - 3000);
  test_record();
  for (int cell = 4; cell <= 8; cell += 4) {
    static uint8_t tree[1024];
    test_tree(tree, make_tree(tree, 0xAFF39000, 0xAFFFEB42, cell));
  }
  for (int i = 1; i < count; i++) {
    FILE *f = fopen(arguments[i], "rb");
    if (!f) { printf("打不开 %s\n", arguments[i]); return 1; }
    fseek(f, 0, SEEK_END);
    const size_t size = (size_t)ftell(f);
    uint8_t *tree = malloc(size);
    rewind(f);
    if (fread(tree, 1, size, f) != size) return 1;
    fclose(f);
    test_tree(tree, be32(tree + 4) < size ? be32(tree + 4) : size);
    free(tree);
  }
  printf("%d 项检查，%d 项失败\n", checks, failures);
  return failures != 0;
}
