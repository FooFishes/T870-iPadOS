/* 用穷举对照验证 GpuStreams.c。编译：gcc -I. tests/gpu_streams_test.c GpuStreams.c */
#include "GpuStreams.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok && failures++ < 10) printf("失败：%s\n", what); }
static int matches(uint32_t smr, unsigned stream) {
  return (smr >> 31) && !(((smr ^ stream) & 0x7fff) & ~(smr >> 16 & 0x7fff));
}

int main(void) {
  srand(870);
  /* 重叠判断与逐个 stream 比较的结果一致。只用低 6 位，便于穷举 */
  for (int n = 0; n < 4000; n++) {
    uint32_t smr = (rand() & 1 ? GPU_SMR_VALID : 0) | (uint32_t)(rand() & 63) << 16 | (rand() & 63);
    uint16_t id = rand() & 63, mask = rand() & 63;
    int expected = 0;
    for (unsigned s = 0; s < 64; s++) expected |= matches(smr, s) && matches(gpu_smr(id, mask), s);
    check(gpu_smr_overlaps(smr, id, mask) == expected, "重叠");
  }
  /* 选位：返回的位置写入后，要的每个 stream 都恰好匹配一项 */
  for (int n = 0; n < 4000; n++) {
    uint32_t smr[8];
    for (int i = 0; i < 8; i++) smr[i] = (rand() % 3 ? GPU_SMR_VALID : 0) | (uint32_t)(rand() & 5) << 16 | (rand() & 63);
    uint16_t id = rand() & 63, mask = rand() & 9;
    int slot = gpu_stream_slot(smr, 8, id, mask), empty = 0;
    for (int i = 0; i < 8; i++) empty |= !(smr[i] >> 31);
    check(slot >= -2 && slot < 8, "范围");
    if (slot == -2) check(!empty, "没有空位");
    if (slot >= 0) {
      smr[slot] = gpu_smr(id, mask);
      /* 只检查第一处冲突之前就能确定的情形：完全相同的登记在前时，后面的冲突留给硬件报告 */
      int clean = 1;
      for (int i = 0; i < 8; i++) clean &= i == slot || !gpu_smr_overlaps(smr[i], id, mask);
      for (unsigned s = 0; clean && s < 64; s++) {
        int hits = 0;
        for (int i = 0; i < 8; i++) hits += matches(smr[i], s);
        if (matches(gpu_smr(id, mask), s)) check(hits == 1, "恰好匹配一项");
      }
    }
  }
  /* 本机的情形：GMU 的 stream 是 5，掩码 0x400 */
  uint32_t smr[4] = {0}, s2cr[4] = {0};
  check(gpu_stream_slot(smr, 4, 5, 0x400) == 0, "空表用第 0 项");
  smr[0] = gpu_smr(0, 0x401);
  check(gpu_stream_slot(smr, 4, 5, 0x400) == 1, "跳过 GPU 自己的登记");
  smr[2] = gpu_smr(5, 0x400);
  check(gpu_stream_slot(smr, 4, 5, 0x400) == 2, "已有登记优先于空位");
  smr[1] = gpu_smr(4, 0x401);
  check(gpu_stream_slot(smr, 4, 5, 0x400) == -1, "部分覆盖");
  s2cr[0] = gpu_s2cr(1);
  check(gpu_bank_in_use(smr, s2cr, 4, 1, 3) && !gpu_bank_in_use(smr, s2cr, 4, 1, 0) && !gpu_bank_in_use(smr, s2cr, 4, 2, 3), "上下文占用");
  s2cr[0] |= GPU_S2CR_FAULT;
  check(!gpu_bank_in_use(smr, s2cr, 4, 1, 3), "拒绝类型不算占用");
  printf("%s：%u 项检查，%u 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
