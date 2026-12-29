// UfsCore 的电脑端测试。编译运行：
//   clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -I.. ufs_core_test.c ../UfsCore.c -o /tmp/t && /tmp/t
#include "UfsCore.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("失败 %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)

static _Alignas(4096) uint8_t page[4096];
#define PA 0xc1234000ull
#define DATA 0xc5678000ull

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void w32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void w64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static void test_wire_layout(void) {
  struct ufs_command c;
  CHECK(ufs_cmd_read(&c, 0x12345678, 64, 4096, 1ull << 33));
  CHECK(ufs_prepare(page, PA, &c, 3, DATA, 0));
  static const uint8_t utrd[32] = {
    0, 0, 0, 0x14, 0, 0, 0, 0, 0x0f, 0, 0, 0, 0, 0, 0, 0,     // 类型 1，设备到主机，无加密，OCS 无效
    0x00, 0x44, 0x23, 0xc1, 0, 0, 0, 0, 0x80, 0, 0x80, 0, 1, 0, 0, 1,
  };
  CHECK(!memcmp(page, utrd, 32));
  static const uint8_t upiu[32] = {
    0x01, 0x40, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 0,     // 256 KiB
    0x28, 0, 0x12, 0x34, 0x56, 0x78, 0, 0, 64, 0, 0, 0, 0, 0, 0, 0,
  };
  CHECK(!memcmp(page + UFS_REQUEST_OFFSET, upiu, 32));
  CHECK(le32(page + UFS_PRDT_OFFSET) == (uint32_t)DATA && le32(page + UFS_PRDT_OFFSET + 12) == 0x3ffff);
  // 超过 32 位的地址用 READ(16)
  CHECK(ufs_cmd_read(&c, 0x100000000ull, 1, 4096, 1ull << 33) && c.cdb[0] == 0x88 && c.cdb[5] == 1 && c.cdb[13] == 1);
  CHECK(ufs_cmd_read(&c, 0xffffffffull, 1, 4096, 1ull << 33) && c.cdb[0] == 0x28);
  CHECK(ufs_cmd_read(&c, 0xffffffffull, 2, 4096, 1ull << 33) && c.cdb[0] == 0x88);
}

static void test_read_bounds(void) {
  struct ufs_command c;
  CHECK(ufs_cmd_read(&c, 99, 1, 4096, 100));
  CHECK(!ufs_cmd_read(&c, 100, 1, 4096, 100));
  CHECK(!ufs_cmd_read(&c, 99, 2, 4096, 100));
  CHECK(!ufs_cmd_read(&c, UINT64_MAX, 1, 4096, 100));
  CHECK(!ufs_cmd_read(&c, 0, 0, 4096, 100));
  CHECK(!ufs_cmd_read(&c, 0, 65, 4096, 1000));
  CHECK(!ufs_cmd_read(&c, 0, 1, 0, 100));
  CHECK(!ufs_cmd_read(&c, 0, UINT32_MAX, 512, UINT64_MAX));
}

// 对全部 256 个操作码、全部服务动作和数据方向，只有白名单里的能通过
static void test_whitelist(void) {
  static const uint8_t allowed[] = {0x00, 0x12, 0x28, 0x88, 0xa0};
  int passed = 0;
  for (int op = 0; op < 256; op++) for (int action = 0; action < 32; action++) for (int length = 0; length <= 4096; length += 4096) {
    struct ufs_command c = {.cdb = {(uint8_t)op, (uint8_t)action}, .length = (uint32_t)length};
    // 0x35 是把设备缓存写入闪存，不带数据，也不带任何选项
    bool expected = memchr(allowed, op, sizeof allowed) || (op == 0x9e && action == 0x10) || (op == 0x35 && !action && !length);
    bool got = ufs_prepare(page, PA, &c, 0, DATA, 0);
    CHECK(got == expected);
    passed += got;
    // 绕过 ufs_prepare、直接改写命令页，也会被最后一道检查拦下
    struct ufs_command ok;
    ufs_cmd_read(&ok, 0, 1, 4096, 100);
    CHECK(ufs_prepare(page, PA, &ok, 0, DATA, 0));
    page[UFS_REQUEST_OFFSET + 16] = (uint8_t)op;
    page[UFS_REQUEST_OFFSET + 17] = (uint8_t)action;
    CHECK(ufs_guard(page, PA, 0) == (expected && op != 0x35));   // 这里改写的是带数据的命令
  }
  CHECK(passed == (5 * 32 + 1) * 2 + 1);
  // 会改变介质或设备状态的命令，逐个点名
  static const uint8_t forbidden[] = {0x04, 0x0a, 0x15, 0x1b, 0x1d, 0x2a, 0x2e, 0x3b, 0x41, 0x42, 0x48, 0x55, 0x5f, 0x89, 0x8a, 0x8e, 0x91, 0x93, 0xaa, 0xb5};
  for (size_t i = 0; i < sizeof forbidden; i++) {
    struct ufs_command c = {.cdb = {forbidden[i]}, .length = 4096};
    CHECK(!ufs_prepare(page, PA, &c, 0, DATA, 0));
  }
}

static void test_guard_tampering(void) {
  struct ufs_command c;
  ufs_cmd_read(&c, 0, 1, 4096, 100);
#define TAMPER(statement) do { CHECK(ufs_prepare(page, PA, &c, 0, DATA, 0)); statement; CHECK(!ufs_guard(page, PA, 0)); } while (0)
  TAMPER(page[3] = 0x12);                          // 主机到设备
  TAMPER(page[3] = 0x16);                          // 方向为保留值
  TAMPER(page[2] |= 0x80);                         // 开启加密
  TAMPER(page[UFS_REQUEST_OFFSET + 1] = 0x20);     // UPIU 写标志
  TAMPER(page[UFS_REQUEST_OFFSET + 1] = 0x60);
  TAMPER(page[UFS_PRDT_OFFSET + 13] = 0xff);       // 数据区比命令长
  TAMPER(page[28] = 2);
  TAMPER(page[17] ^= 0x10);                        // 描述符指向别处
  for (int type = 0; type < 256; type++) {         // 查询请求、数据输出、任务管理等
    if (type == 0x01) continue;
    TAMPER(page[UFS_REQUEST_OFFSET] = (uint8_t)type);
  }
  CHECK(ufs_prepare_nop(page, PA) && ufs_guard(page, PA, 0));
  page[UFS_REQUEST_OFFSET] = 0x16;
  CHECK(!ufs_guard(page, PA, 0));
  CHECK(!ufs_prepare(page, PA + 64, &c, 0, DATA, 0) && !ufs_prepare(page, PA, &c, 0, DATA + 2, 0));
}

// 用另一种方法算出的结果作对照：范围内的每一块都在窗口里
static bool inside(uint64_t lba, uint32_t blocks, const struct ufs_window *w) {
  for (uint32_t i = 0; i < blocks; i++) if (lba + i < w->first || lba + i > w->first + w->blocks - 1) return false;
  return blocks;
}

static void test_write_window(void) {
  struct ufs_command c;
  const struct ufs_window w = {.first = 1000, .blocks = 50, .block_size = 4096, .lun = 0}, empty = {.first = 1000, .block_size = 4096};
  int passed = 0;
  for (uint64_t lba = 930; lba < 1120; lba++) for (uint32_t blocks = 1; blocks <= 64; blocks++) {
    CHECK(ufs_cmd_write(&c, lba, blocks, 4096, 5000));
    bool got = ufs_prepare(page, PA, &c, 0, DATA, &w);
    CHECK(got == inside(lba, blocks, &w));
    passed += got;
    if (!got) continue;
    CHECK(!ufs_guard(page, PA, 0) && !ufs_guard(page, PA, &empty));
    CHECK(!ufs_prepare(page, PA, &c, 1, DATA, &w));           // 别的逻辑单元
  }
  CHECK(passed == 50 * 51 / 2);
  // 超过 32 位的地址；回绕不能绕过检查
  const struct ufs_window high = {.first = 0x100000000ull, .blocks = 8, .block_size = 4096};
  CHECK(ufs_cmd_write(&c, 0x100000007ull, 1, 4096, 1ull << 33) && c.cdb[0] == 0x8a && ufs_prepare(page, PA, &c, 0, DATA, &high));
  CHECK(ufs_cmd_write(&c, 7, 1, 4096, 1ull << 33) && !ufs_prepare(page, PA, &c, 0, DATA, &high));
  CHECK(ufs_cmd_write(&c, 0x100000008ull, 1, 4096, 1ull << 33) && !ufs_prepare(page, PA, &c, 0, DATA, &high));
  const struct ufs_window wrapped = {.first = UINT64_MAX - 3, .blocks = 100, .block_size = 4096};
  CHECK(ufs_cmd_write(&c, 5, 1, 4096, 100) && !ufs_prepare(page, PA, &c, 0, DATA, &wrapped));
  // 请求的内容：主机到设备，UPIU 写标志
  CHECK(ufs_cmd_write(&c, 1010, 2, 4096, 5000) && ufs_prepare(page, PA, &c, 0, DATA, &w));
  static const uint8_t upiu[32] = {0x01, 0x20, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x20, 0, 0x2a, 0, 0, 0, 0x03, 0xf2, 0, 0, 2};
  CHECK(page[3] == 0x12 && !memcmp(page + UFS_REQUEST_OFFSET, upiu, 32));
#define TAMPER_WRITE(statement) do { CHECK(ufs_prepare(page, PA, &c, 0, DATA, &w)); statement; CHECK(!ufs_guard(page, PA, &w)); } while (0)
  uint8_t *request = page + UFS_REQUEST_OFFSET;
  TAMPER_WRITE(page[3] = 0x14);                    // 方向与命令不符
  TAMPER_WRITE(request[1] = 0x40);
  TAMPER_WRITE(request[1] = 0);
  TAMPER_WRITE(request[2] = 1);
  TAMPER_WRITE(request[17] = 0x08);
  TAMPER_WRITE(request[18] = 1);                   // 地址高位
  TAMPER_WRITE(request[20] = 0);
  TAMPER_WRITE(request[23] = 1);                   // 块数与数据长度不符
  TAMPER_WRITE(request[24] = 1);
  TAMPER_WRITE(request[24] = 3);
  TAMPER_WRITE(page[UFS_PRDT_OFFSET + 13] = 0x3f);
  // 其他会改变介质的命令，有窗口也不放行：FORMAT、UNMAP、WRITE BUFFER、MODE SELECT、SECURITY PROTOCOL OUT 等
  for (int op = 0; op < 256; op++) {
    if (op == 0x2a) continue;
    TAMPER_WRITE(request[16] = (uint8_t)op);
  }
  // 读命令不受窗口影响，也不能借窗口变成写
  CHECK(ufs_cmd_read(&c, 1010, 2, 4096, 5000) && ufs_prepare(page, PA, &c, 0, DATA, &w));
  page[3] = 0x12; request[1] = 0x20;
  CHECK(!ufs_guard(page, PA, &w));
  CHECK(!ufs_cmd_write(&c, 4999, 2, 4096, 5000) && !ufs_cmd_write(&c, 0, 65, 4096, 5000) && !ufs_cmd_write(&c, 0, 0, 4096, 5000));
  ufs_cmd_synchronize_cache(&c);
  CHECK(ufs_prepare(page, PA, &c, 0, DATA, 0) && page[3] == 0x10 && request[16] == 0x35);
}

static void respond(uint8_t ocs, uint8_t type, uint8_t response, uint8_t status) {
  uint8_t *r = page + UFS_RESPONSE_OFFSET;
  memset(r, 0, UFS_RESPONSE_SIZE);
  page[8] = ocs; r[0] = type; r[2] = page[UFS_REQUEST_OFFSET + 2]; r[6] = response; r[7] = status;
}

static void test_decode(void) {
  struct ufs_command c;
  struct ufs_result r;
  uint8_t *a = page + UFS_RESPONSE_OFFSET;
  ufs_prepare_nop(page, PA);
  CHECK(ufs_decode(page, &r) == UFS_PENDING);
  respond(0, 0x20, 0, 0); CHECK(ufs_decode(page, &r) == UFS_OK);
  respond(0, 0x21, 0, 0); CHECK(ufs_decode(page, &r) == UFS_BAD_RESPONSE);
  ufs_cmd_read(&c, 0, 1, 4096, 100);
  ufs_prepare(page, PA, &c, 2, DATA, 0);
  page[8] = 0; // 只写回了状态，没有写响应
  CHECK(ufs_decode(page, &r) == UFS_BAD_RESPONSE);
  respond(0, 0x21, 0, 0); CHECK(ufs_decode(page, &r) == UFS_OK && r.transferred == 4096);
  a[2] = 1; CHECK(ufs_decode(page, &r) == UFS_BAD_RESPONSE);
  respond(0, 0x21, 0, 0); a[3] = 1; CHECK(ufs_decode(page, &r) == UFS_BAD_RESPONSE);
  respond(0, 0x21, 1, 0); CHECK(ufs_decode(page, &r) == UFS_TARGET_FAILURE);
  for (uint8_t ocs = 1; ocs < 15; ocs++) { respond(ocs, 0x21, 0, 0); CHECK(ufs_decode(page, &r) == UFS_HOST_ERROR && r.ocs == ocs); }
  respond(0, 0x21, 0, 0); a[1] = 0x20; a[14] = 0x0c; CHECK(ufs_decode(page, &r) == UFS_SHORT_READ && r.transferred == 1024);
  a[13] = 1; CHECK(ufs_decode(page, &r) == UFS_BAD_RESPONSE);
  respond(0, 0x21, 0, 0); a[1] = 0x40; CHECK(ufs_decode(page, &r) == UFS_BAD_RESPONSE);
  respond(0, 0x21, 0, 8); CHECK(ufs_decode(page, &r) == UFS_BUSY_RETRY);
  respond(0, 0x21, 0, 0x28); CHECK(ufs_decode(page, &r) == UFS_BUSY_RETRY);
  respond(0, 0x21, 0, 0x18); CHECK(ufs_decode(page, &r) == UFS_CHECK_CONDITION);
  respond(0, 0x21, 0, 2); a[11] = 20; a[33] = 18; a[34] = 0x70; a[36] = 6; a[46] = 0x29;
  CHECK(ufs_decode(page, &r) == UFS_UNIT_ATTENTION && r.asc == 0x29);
  a[6] = 1; CHECK(ufs_decode(page, &r) == UFS_UNIT_ATTENTION); a[6] = 0; // response 同时报失败
  a[36] = 5; a[46] = 0x20; CHECK(ufs_decode(page, &r) == UFS_CHECK_CONDITION && r.sense_key == 5 && r.asc == 0x20);
  a[34] = 0x72; a[35] = 6; CHECK(ufs_decode(page, &r) == UFS_UNIT_ATTENTION);
  a[32] = 0xff; a[33] = 0xff; CHECK(ufs_decode(page, &r) == UFS_CHECK_CONDITION && !r.sense_key); // 长度越界
}

static void test_adoption(void) {
  struct ufs_snapshot good = {.has_gcc = true, .gdsc = 1u << 31, .ahb = 0x80000003, .axi = 1, .cap = 0x1587031f, .version = 0x300, .hce = 1, .hcs = 0x10f}, s = good;
  CHECK(ufs_check_host(&s) == UFS_ADOPT_OK);
#define BAD(change, verdict) do { s = good; change; CHECK(ufs_check_host(&s) == verdict); } while (0)
  BAD(s.gdsc = 0, UFS_ADOPT_POWER_OFF); BAD(s.ahb = 0x80000002, UFS_ADOPT_CLOCK_OFF); BAD(s.axi = 0, UFS_ADOPT_CLOCK_OFF);
  BAD(s.cap = UINT32_MAX, UFS_ADOPT_DEAD_BUS); BAD(s.version = 0, UFS_ADOPT_DEAD_BUS); BAD(s.hce = 0, UFS_ADOPT_DISABLED);
  BAD(s.hcs = 0x10e, UFS_ADOPT_NO_LINK); BAD(s.hcs = 0x109, UFS_ADOPT_NOT_READY); BAD(s.doorbell = 1, UFS_ADOPT_BUSY); BAD(s.task_doorbell = 1, UFS_ADOPT_BUSY);
  // SMMU：0x0e0 的各种情况
  int m;
  uint32_t smr[3] = {0x80000820, 0x800000e0, 0x000000e0}, s2cr[3] = {0, 1u << 16, 0};
  CHECK(ufs_smmu_stream(1u << 10, smr, s2cr, 3, 0xe0, &m) == UFS_STREAM_BYPASS && m == 1);
  s2cr[1] = 0; CHECK(ufs_smmu_stream(0, smr, s2cr, 3, 0xe0, &m) == UFS_STREAM_TRANSLATED);
  s2cr[1] = 2u << 16; CHECK(ufs_smmu_stream(0, smr, s2cr, 3, 0xe0, &m) == UFS_STREAM_FAULT);
  CHECK(ufs_smmu_stream(1, smr, s2cr, 3, 0xe0, &m) == UFS_STREAM_BYPASS);
  smr[1] = 0xe0; // 固件的条目已被作废，由 USFCFG 决定
  CHECK(ufs_smmu_stream(0, smr, s2cr, 3, 0xe0, &m) == UFS_STREAM_BYPASS && m == -1);
  CHECK(ufs_smmu_stream(1u << 10, smr, s2cr, 3, 0xe0, &m) == UFS_STREAM_FAULT);
  smr[1] = 0x840000e0; s2cr[1] = 1u << 16; CHECK(ufs_smmu_stream(1u << 10, smr, s2cr, 3, 0x4e0, &m) == UFS_STREAM_BYPASS && m == 1); // 掩码
  {
    // 真机上引导程序留下的条目：UFS 是第 2、3 组，各用一个上下文
    uint32_t g[5] = {0, 0x800000c0, 0x800004e0, 0x800000e0, 0x84020820}, c[5] = {0, 1, 2, 3, 4};
    CHECK(ufs_smmu_stream(0x2c0406, g, c, 5, 0xe0, &m) == UFS_STREAM_TRANSLATED && m == 3);
    CHECK(ufs_smmu_stream(0x2c0406, g, c, 5, 0x4e0, &m) == UFS_STREAM_TRANSLATED && m == 2);
    CHECK(ufs_smmu_bank_offset(0x6000004a, 3) == 0x83000 && ufs_smmu_bank_offset(0x86000000, 0) == 0x20000);
    CHECK(ufs_smmu_bank_exclusive(g, c, 5, 3) && !ufs_smmu_bank_exclusive(g, c, 5, 0)); // 第 0 组无效
    c[1] = 3; CHECK(!ufs_smmu_bank_exclusive(g, c, 5, 3));
    c[1] = 0x10003; CHECK(ufs_smmu_bank_exclusive(g, c, 5, 3));                          // BYPASS 不使用上下文
  }
}

static void test_parsers(void) {
  uint8_t d[64] = {0, 0, 0, 0, 0x01, 0xdc, 0xbf, 0xff, 0, 0, 0x10, 0};
  struct ufs_capacity cap;
  CHECK(ufs_parse_capacity(d, 32, &cap) && cap.blocks == 0x1dcc000 && cap.block_size == 4096);
  CHECK(!ufs_parse_capacity(d, 8, &cap));
  d[10] = 0x11; CHECK(!ufs_parse_capacity(d, 32, &cap)); d[10] = 0x10;
  memset(d, 0xff, 8); CHECK(!ufs_parse_capacity(d, 32, &cap));
  uint8_t q[36] = {0};
  memcpy(q + 8, "SAMSUNG KLUDG4UHDC-B0E1 0100", 28);
  struct ufs_identity id;
  CHECK(ufs_parse_inquiry(q, 36, &id) && !strcmp(id.vendor, "SAMSUNG") && !strcmp(id.product, "KLUDG4UHDC-B0E1") && !strcmp(id.revision, "0100"));
  CHECK(!ufs_parse_inquiry(q, 35, &id));
  uint8_t l[40] = {0, 0, 0, 32}; l[17] = 4; l[24] = 0xc1; l[25] = 0x50; l[33] = 200;
  uint32_t map;
  CHECK(ufs_parse_luns(l, 40, &map) == 2 && map == 0x11);
  l[3] = 64; CHECK(ufs_parse_luns(l, 40, &map) == -1);
  l[3] = 30; CHECK(ufs_parse_luns(l, 40, &map) == -1);
  CHECK(ufs_crc32((const uint8_t *)"123456789", 9) == 0xcbf43926);
}

static void seal(uint8_t *h) { w32(h + 16, 0); w32(h + 16, ufs_crc32(h, 92)); }
static void test_gpt(void) {
  static uint8_t table[128 * 128], h[4096];
  const uint64_t blocks = 100000;
  uint8_t *e = table + 128;
  e[0] = 1; w64(e + 32, 6); w64(e + 40, 99); e[56] = 'b'; e[58] = 'o'; e[60] = 0xff; e[61] = 0xff;
  uint8_t *bad = table + 256;
  bad[0] = 1; w64(bad + 32, 500); w64(bad + 40, blocks);
  memcpy(h, "EFI PART", 8); w32(h + 8, 0x10000); w32(h + 12, 92); w64(h + 24, 1); w64(h + 40, 6); w64(h + 48, blocks - 6);
  w64(h + 72, 2); w32(h + 80, 128); w32(h + 84, 128); w32(h + 88, ufs_crc32(table, sizeof table)); seal(h);
  struct ufs_gpt g;
  struct ufs_partition p;
  CHECK(ufs_gpt_header(h, 4096, blocks, &g) && g.table_blocks == 4 && ufs_gpt_table_valid(&g, table, sizeof table));
  CHECK(ufs_gpt_partition(&g, table, 0, &p) == 0);
  CHECK(ufs_gpt_partition(&g, table, 1, &p) == 1 && p.first == 6 && p.last == 99 && !strcmp(p.name, "bo?"));
  CHECK(ufs_gpt_partition(&g, table, 2, &p) == -1 && ufs_gpt_partition(&g, table, 128, &p) == -1);
  table[5] ^= 1; CHECK(!ufs_gpt_table_valid(&g, table, sizeof table)); table[5] ^= 1;
  CHECK(!ufs_gpt_table_valid(&g, table, 128));
  uint8_t saved[4096]; memcpy(saved, h, 4096);
#define BADGPT(change) do { memcpy(h, saved, 4096); change; seal(h); CHECK(!ufs_gpt_header(h, 4096, blocks, &g)); } while (0)
  BADGPT(h[0] = 0); BADGPT(w32(h + 12, 5000)); BADGPT(w32(h + 12, 20)); BADGPT(w64(h + 24, 2)); BADGPT(w64(h + 48, blocks));
  BADGPT(w64(h + 72, 1)); BADGPT(w64(h + 72, UINT64_MAX)); BADGPT(w32(h + 80, 0)); BADGPT(w32(h + 80, UINT32_MAX));
  BADGPT(w32(h + 84, 64)); BADGPT(w32(h + 84, 200)); BADGPT(w64(h + 40, 5)); BADGPT(w64(h + 40, blocks));
  memcpy(h, saved, 4096); h[50] ^= 1; CHECK(!ufs_gpt_header(h, 4096, blocks, &g)); // 校验和
}

// 随机数据不能让解析越界（配合 AddressSanitizer）
static void test_fuzz(void) {
  srand(870);
  for (int round = 0; round < 200000; round++) {
    uint8_t *d = malloc(64);
    for (int i = 0; i < 64; i++) d[i] = (uint8_t)rand();
    uint32_t map; struct ufs_capacity cap; struct ufs_identity id;
    ufs_parse_luns(d, 64, &map); ufs_parse_capacity(d, 64, &cap); ufs_parse_inquiry(d, 64, &id);
    free(d);
    struct ufs_result r;
    page[8] = 0;
    for (int i = 0; i < 40; i++) page[UFS_RESPONSE_OFFSET + i] = (uint8_t)rand();
    if (round & 1) { page[UFS_RESPONSE_OFFSET] = 0x21; page[UFS_RESPONSE_OFFSET + 6] = 0; page[UFS_RESPONSE_OFFSET + 7] = 2; page[UFS_RESPONSE_OFFSET + 3] = 0; page[UFS_RESPONSE_OFFSET + 2] = page[UFS_REQUEST_OFFSET + 2]; }
    ufs_decode(page, &r);
  }
}

int main(void) {
  test_wire_layout(); test_read_bounds(); test_whitelist(); test_guard_tampering(); test_write_window(); test_decode();
  test_adoption(); test_parsers(); test_gpt(); test_fuzz();
  printf("%s：%d 项检查，%d 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
