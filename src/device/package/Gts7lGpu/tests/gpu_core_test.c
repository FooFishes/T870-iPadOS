/* 验证 GpuCore.c。编译：gcc -I. [-DMESA_REGISTERS -I<Mesa 生成的头文件目录>] tests/gpu_core_test.c GpuCore.c */
#include "GpuCore.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef MESA_REGISTERS
/* 这些头文件互相依赖，还用到 Mesa 自己的两个转换函数；这里只取寄存器编号 */
static inline uint32_t fui(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
#define _mesa_float_to_half(f) ((uint16_t)(f))
#include "adreno_common.xml.h"
#include "a6xx_enums.xml.h"
#include "a7xx_enums.xml.h"
#include "adreno_pm4.xml.h"
#include "a6xx.xml.h"
#endif

static unsigned checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok && failures++ < 20) printf("失败：%s\n", what); }

static uint32_t registers[0x10000];
static uint8_t written[0x10000];
static unsigned writes;
static uint32_t read_register(void *c, uint32_t reg) { (void)c; return registers[reg]; }
static void write_register(void *c, uint32_t reg, uint32_t value) {
  (void)c;
  check(reg < 0x10000, "寄存器编号超出范围");
  registers[reg] = value; written[reg]++; writes++;
}
static const struct gpu_io io = {0, read_register, write_register};

/* 复位流程用的模拟总线：收到停止请求后过一段时间才回应 */
static uint32_t log_reg[16], log_value[16], bus[2], answer_after, clock_us, asked_at[2], reset_from, reset_for;
static unsigned logged;
static uint32_t bus_read(void *c, uint32_t reg) {
  (void)c;
  unsigned side = reg == GPU_GBIF_HALT + 1;
  if (reg != GPU_RBBM_GBIF_HALT + 1 && !side) return 0;
  return clock_us - asked_at[side] >= answer_after ? bus[side] : 0;
}
static void bus_write(void *c, uint32_t reg, uint32_t value) {
  (void)c;
  if (logged < 16) { log_reg[logged] = reg; log_value[logged++] = value; }
  if (reg == GPU_RBBM_GBIF_HALT || reg == GPU_GBIF_HALT) { bus[reg == GPU_GBIF_HALT] = value; asked_at[reg == GPU_GBIF_HALT] = clock_us; }
  if (reg == GPU_RBBM_SW_RESET_CMD) { if (value) reset_from = clock_us; else reset_for = clock_us - reset_from; }
}
static void bus_delay(void *c, unsigned us) { (void)c; clock_us += us; }
static void test_reset(void) {
  static const struct gpu_io bus_io = {0, bus_read, bus_write};
  static const uint32_t expected[8][2] = {{GPU_RBBM_INT_0_MASK, 0}, {GPU_CP_SQE_CNTL, 3}, {GPU_RBBM_GBIF_HALT, 1}, {GPU_GBIF_HALT, 1}, {GPU_GBIF_HALT, 2},
    {GPU_GBIF_HALT, 0}, {GPU_RBBM_SW_RESET_CMD, 1}, {GPU_RBBM_SW_RESET_CMD, 0}};
  for (unsigned round = 0; round < 40; round++) {
    /* 前 20 轮总线会回应，后 20 轮不回应：要能放弃，并且仍然完成复位 */
    int silent = round >= 20;
    logged = 0; reset_for = 0; clock_us = 0; answer_after = silent ? 1u << 30 : round * 7;
    unsigned result = gpu_core_reset(&bus_io, bus_delay);
    check(result == (silent ? 7u : 0u), "总线的回应");
    check(logged == 8, "复位的步骤数");
    for (unsigned i = 0; i < 8 && i < logged; i++) check(log_reg[i] == expected[i][0] && log_value[i] == expected[i][1], "复位的步骤");
    check(reset_for >= 100 && clock_us <= 3200, "复位的时间");
  }
}

/* 独立实现的命令头解析：校验位使每个字段（连同校验位）中 1 的个数为奇数 */
static int parse(uint32_t header, uint32_t *opcode, uint32_t *count) {
  if (header >> 28 != 7 || (header >> 24 & 0xf) || (header & 0x4000)) return 0;
  *count = header & 0x3fff; *opcode = header >> 16 & 0x7f;
  return __builtin_popcount(header & 0xbfff) % 2 == 1 && __builtin_popcount(header >> 16 & 0xff) % 2 == 1;
}

int main(void) {
#ifdef MESA_REGISTERS
#define SAME(name) check((uint32_t)GPU_##name == (uint32_t)REG_A6XX_##name, #name)
  SAME(RBBM_GBIF_CLIENT_QOS_CNTL); SAME(RBBM_GBIF_HALT); SAME(RBBM_INTERFACE_HANG_INT_CNTL); SAME(RBBM_INT_CLEAR_CMD); SAME(RBBM_INT_0_MASK);
  SAME(RBBM_CLOCK_CNTL); SAME(RBBM_SW_RESET_CMD); SAME(RBBM_INT_0_STATUS); SAME(RBBM_STATUS); SAME(RBBM_STATUS3); SAME(RBBM_PERFCTR_CNTL); SAME(RBBM_PERFCTR_GPU_BUSY_MASKED);
  SAME(CP_RB_BASE); SAME(CP_RB_CNTL); SAME(CP_RB_RPTR_ADDR); SAME(CP_RB_RPTR); SAME(CP_RB_WPTR); SAME(CP_SQE_CNTL); SAME(CP_HW_FAULT);
  SAME(CP_INTERRUPT_STATUS); SAME(CP_PROTECT_STATUS); SAME(CP_STATUS_1); SAME(CP_SQE_INSTR_BASE); SAME(CP_ADDR_MODE_CNTL); SAME(CP_APRIV_CNTL);
  SAME(CP_ROQ_THRESHOLDS_1); SAME(CP_ROQ_THRESHOLDS_2); SAME(CP_MEM_POOL_SIZE); SAME(CP_SQE_STAT_ADDR); SAME(CP_SQE_STAT_DATA); SAME(CP_IB1_BASE);
  SAME(CP_IB1_REM_SIZE); SAME(CP_ALWAYS_ON_COUNTER); SAME(CP_AHB_CNTL); SAME(VSC_ADDR_MODE_CNTL); SAME(UCHE_ADDR_MODE_CNTL); SAME(UCHE_MODE_CNTL);
  SAME(UCHE_WRITE_RANGE_MAX); SAME(UCHE_WRITE_THRU_BASE); SAME(UCHE_TRAP_BASE); SAME(UCHE_CACHE_WAYS); SAME(UCHE_FILTER_CNTL); SAME(UCHE_CLIENT_PF);
  SAME(GBIF_QSB_SIDE0); SAME(GBIF_HALT); SAME(GRAS_ADDR_MODE_CNTL); SAME(RB_ADDR_MODE_CNTL); SAME(RB_NC_MODE_CNTL); SAME(VPC_ADDR_MODE_CNTL);
  SAME(PC_DBG_ECO_CNTL); SAME(PC_ADDR_MODE_CNTL); SAME(VFD_ADDR_MODE_CNTL); SAME(SP_ADDR_MODE_CNTL); SAME(SP_NC_MODE_CNTL); SAME(TPL1_ADDR_MODE_CNTL);
  SAME(TPL1_NC_MODE_CNTL); SAME(HLSQ_ADDR_MODE_CNTL); SAME(RBBM_SECVID_TSB_TRUSTED_BASE); SAME(RBBM_SECVID_TSB_TRUSTED_SIZE);
  SAME(RBBM_SECVID_TSB_CNTL); SAME(RBBM_SECVID_TSB_ADDR_MODE_CNTL);
  check(GPU_CP_PERFCTR_CP_SEL_0 == REG_A6XX_CP_PERFCTR_CP_SEL(0), "CP_PERFCTR_CP_SEL");
  check(GPU_TPL1_BICUBIC_WEIGHTS_TABLE_0 == REG_A6XX_TPL1_BICUBIC_WEIGHTS_TABLE(0), "TPL1_BICUBIC_WEIGHTS_TABLE");
  check(GPU_RBBM_PERFCTR_CP_0 == REG_A6XX_RBBM_PERFCTR_CP(0) && GPU_RBBM_GBIF_HALT + 1 == REG_A6XX_RBBM_GBIF_HALT_ACK &&
        GPU_GBIF_HALT + 1 == REG_A6XX_GBIF_HALT_ACK, "计数器和总线回应");
  check(GPU_GBIF_QSB_SIDE0 + 3 == REG_A6XX_GBIF_QSB_SIDE3, "GBIF_QSB_SIDE3");
#define SAME_OP(name) check((int)GPU_OP_##name == (int)CP_##name, "CP_" #name)
  SAME_OP(NOP); SAME_OP(WAIT_FOR_IDLE); SAME_OP(MEM_WRITE); SAME_OP(WAIT_REG_MEM); SAME_OP(EVENT_WRITE); SAME_OP(ME_INIT); SAME_OP(SET_SECURE_MODE);
  check(GPU_EVENT_CACHE_FLUSH_TS == CACHE_FLUSH_TS && !(GPU_EVENT_CACHE_FLUSH_TS & CP_EVENT_WRITE_0_TIMESTAMP), "完成事件");
#endif
  test_reset();
  gpu_core_setup(&io);
  for (unsigned i = 0; i < 0x10000; i++) if (written[i]) check(written[i] == 1, "同一个寄存器写了两次");
  check(writes > 50 && !written[GPU_CP_SQE_CNTL] && !written[GPU_CP_RB_WPTR], "设置阶段不能启动命令处理器");
  check(registers[GPU_RB_NC_MODE_CNTL] == 0x816 && registers[GPU_TPL1_NC_MODE_CNTL] == 6 && registers[GPU_SP_NC_MODE_CNTL] == 0x26 &&
        registers[GPU_UCHE_MODE_CNTL] == 0x600000, "压缩格式");

  static uint32_t words[2048];
  struct gpu_ring ring = {words, 0x1000100000ull, sizeof words, 0, 0, 0x1000200040ull};
  gpu_core_start(&io, &ring, 0x1000000000ull);
  check(registers[GPU_CP_RB_CNTL] == (0x0800020au) && registers[GPU_CP_RB_BASE] == 0x100000 && registers[GPU_CP_RB_BASE + 1] == 0x10 &&
        registers[GPU_CP_SQE_INSTR_BASE] == 0 && registers[GPU_CP_SQE_INSTR_BASE + 1] == 0x10 && registers[GPU_CP_SQE_CNTL] == 1, "启动");
  check(gpu_ring_me_init(&ring, 0) && ring.next == 9 && words[0] == 0x70c80008u - 0u, "初始化命令");
  uint32_t opcode, count;
  check(parse(words[0], &opcode, &count) && opcode == GPU_OP_ME_INIT && count == 8 && words[1] == 0x2f && words[2] == 3, "初始化命令的内容");

  /* 随机写入并由模拟的命令处理器取走：顺序和内容都不能变，写不下时要拒绝 */
  srand(650);
  uint32_t reader = 0, total = sizeof words / 4, refused = 0, fence = 0, queue[4096][3], head = 0, tail = 0;
  ring.next = 0;
  for (int step = 0; step < 60000; step++) {
    if (rand() % 5) {
      uint32_t payload[300], n = rand() % 300, op = rand() & 0x7f, before = ring.next, used = (ring.next - reader + total) % total;
      for (uint32_t i = 0; i < n; i++) payload[i] = rand();
      int ok = rand() % 4 ? gpu_ring_packet(&ring, reader, op, payload, n) : (int)gpu_ring_fence(&ring, reader);
      if (!ok) { refused++; check(ring.next == before, "拒绝时不能移动"); check(used + 5 + 1 > total - 300, "还有空间却拒绝"); continue; }
      uint32_t at = before, wrote = (ring.next - before + total) % total;
      check(used + wrote < total, "覆盖了还没有取走的命令");
      check(parse(words[at], &opcode, &count) && count + 1 == wrote, "命令头");
      if (opcode == GPU_OP_EVENT_WRITE && count == 4 && ring.fence == fence + 1 && words[(at + 4) % total] == ring.fence) {
        fence++;
        check(words[(at + 1) % total] == 4 && words[(at + 2) % total] == 0x200040 && words[(at + 3) % total] == 0x10, "完成标志");
      } else check(opcode == op && count == n && (!n || words[(at + n) % total] == payload[n - 1]), "内容");
      queue[tail % 4096][0] = at; queue[tail % 4096][1] = wrote; tail++;
    } else if (head != tail) {
      check(reader == queue[head % 4096][0], "顺序");
      reader = (reader + queue[head % 4096][1]) % total; head++;
    }
  }
  check(refused > 100 && fence > 1000 && ring.fence == fence, "随机测试的覆盖");
  check(!gpu_ring_packet(&ring, total, GPU_OP_NOP, 0, 0) && !gpu_ring_packet(&ring, 0, 0x80, 0, 0) && !gpu_ring_packet(&ring, 0, 0, 0, 0x4000), "参数检查");
  ring.fence = 0xffffffffu; reader = ring.next;
  check(gpu_ring_fence(&ring, reader) == 1, "编号回绕时跳过 0");
  printf("%s：%u 项检查，%u 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
