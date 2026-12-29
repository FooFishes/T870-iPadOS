/* 验证 SecureFirmware.c。编译：gcc -I. tests/secure_firmware_test.c SecureFirmware.c；参数是 a650_zap 的 .mdt 和 .b02，可以没有 */
#include "SecureFirmware.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok && failures++ < 20) printf("失败：%s\n", what); }
static void put(uint8_t *p, uint32_t v, int n) { while (n--) { *p++ = (uint8_t)v; v >>= 8; } }

/* 三段：文件头、签名、一个可加载段 */
static size_t build(uint8_t *mdt, uint32_t hash, uint32_t address, uint32_t file, uint32_t size, uint32_t flags) {
  size_t headers = 52 + 3 * 32;
  memset(mdt, 0, headers + hash);
  memcpy(mdt, "\177ELF\1\1\1", 7);
  put(mdt + 28, 52, 4); put(mdt + 42, 32, 2); put(mdt + 44, 3, 2);
  uint8_t *p = mdt + 52;
  put(p + 16, (uint32_t)headers, 4); put(p + 24, 7u << 24, 4); p += 32;
  put(p + 16, hash, 4); put(p + 20, (hash + 0xfff) & ~0xfffu, 4); put(p + 24, 0x2200000, 4); p += 32;
  put(p, 1, 4); put(p + 8, address, 4); put(p + 12, address, 4); put(p + 16, file, 4); put(p + 20, size, 4); put(p + 24, flags, 4);
  return headers + hash;
}

int main(int argc, char **argv) {
  static uint8_t mdt[65536], copy[65536];
  struct secure_image image;
  check(secure_pas_function(SECURE_PAS_INIT_IMAGE) == 0x42000201 && secure_pas_function(SECURE_PAS_AUTH_AND_RESET) == 0x42000205, "调用编号");
  check(secure_arguments(1, 0) == 1 && secure_arguments(2, 1) == 0x82 && secure_arguments(3, 0) == 3, "参数说明");
  size_t n = build(mdt, 6712, 0x5000, 1676, 1676, 0x8000007);
  check(secure_image_plan(mdt, n, 1676, 0x2000, &image) && image.segment == 2 && image.offset == 0 && image.bytes == 1676 && image.reserved == 0x1000, "正常的固件");
  check(!secure_image_plan(mdt, n, 1675, 0x2000, &image), "段的长度不符");
  check(!secure_image_plan(mdt, n - 1, 1676, 0x2000, &image) && !secure_image_plan(mdt, n + 1, 1676, 0x2000, &image), "长度不符");
  check(!secure_image_plan(mdt, n, 1676, 0x600, &image), "保留内存太小");
  n = build(mdt, 6712, 0x5000, 1676, 1676, 7);
  check(!secure_image_plan(mdt, n, 1676, 0x2000, &image), "不能移动的段");
  n = build(mdt, 6712, 0xfffff000u, 4096, 0xfffffff0u, 0x8000007);
  check(!secure_image_plan(mdt, n, 4096, 0x2000, &image), "地址溢出");
  for (size_t i = 0; i < 200; i++) check(!secure_image_plan(mdt, i, 1676, 0x2000, &image), "截断的文件");
  if (argc > 2) {
    FILE *f = fopen(argv[1], "rb"), *g = fopen(argv[2], "rb");
    n = f ? fread(mdt, 1, sizeof mdt, f) : 0;
    size_t segment = g ? fread(copy, 1, sizeof copy, g) : 0;
    check(secure_image_plan(mdt, n, segment, 0x2000, &image) && image.segment == 2 && image.reserved == 0x1000, "平板自己的固件");
    printf("平板的 a650_zap：%u 字节，保留 %#x\n", image.bytes, image.reserved);
  } else n = build(mdt, 6712, 0x5000, 1676, 1676, 0x8000007);
  /* 随机改动文件头：不能越界（由 ASan 检查），接受的结果必须放得下 */
  srand(13);
  for (int i = 0; i < 200000; i++) {
    memcpy(copy, mdt, n);
    for (int k = rand() % 4 + 1; k--;) copy[rand() % 148] = (uint8_t)rand();
    uint8_t *exact = malloc(n);
    memcpy(exact, copy, n);
    if (secure_image_plan(exact, n, 1676, 0x2000, &image)) check(image.bytes <= image.reserved && image.offset + image.reserved <= 0x2000 && image.bytes == 1676, "放不下的结果");
    free(exact);
  }
  printf("%s：%u 项检查，%u 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
