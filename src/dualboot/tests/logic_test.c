// Menu.c 和 Record.c 的电脑端测试，由 run.sh 编译运行。参数是一份真实的设备树（可以没有）
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../stage/Menu.h"
#include "../stage/Record.h"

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
  }
  record_write(block, 7, 3);
  CHECK(record_read(block, 7) == 0);                  // 3（TWRP）不能作为默认
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static void test_tree(const uint8_t *tree, size_t size) {
  uint8_t *copy = malloc(size);
  uint64_t old = 0, again = 0;
  memcpy(copy, tree, size);
  CHECK(fdt_size(copy) == size);
  CHECK(fdt_move_initrd(copy, size, 0xA8000000, 0xA8CC8348, &old));
  // 只有这两个属性的值变了
  size_t changed = 0, first = 0, last = 0;
  for (size_t i = 0; i < size; i++) if (copy[i] != tree[i]) { if (!changed++) first = i; last = i; }
  CHECK(changed && changed <= 16 && last - first < 64);
  CHECK(fdt_move_initrd(copy, size, old, old + 1, &again) && again == 0xA8000000);
  printf("  设备树 %zu 字节，原来的 ramdisk 在 %#llx，改动 %zu 字节\n", size, (unsigned long long)old, changed);
  // 截断或损坏的设备树：不越界（由 AddressSanitizer 检查），失败时不改动
  for (size_t cut = 0; cut < 400 && cut + 40 < size; cut += 7) {
    uint8_t *part = malloc(size - cut);
    memcpy(part, tree, size - cut);
    CHECK(!cut || !fdt_move_initrd(part, size - cut, 1, 2, &old));
    free(part);
  }
  srand(870);
  for (int round = 0; round < 300; round++) {
    memcpy(copy, tree, size);
    for (int i = 0; i < 20; i++) copy[8 + (size_t)rand() % (round < 150 ? 64 : size - 8)] = (uint8_t)rand();
    fdt_move_initrd(copy, size, 0xA8000000, 0xA9000000, &old);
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
  test_record();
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
