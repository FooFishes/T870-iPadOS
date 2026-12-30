/* SPDX-License-Identifier: MIT */
#include "GpuCore.h"
#include "GpuTables.h"

struct setting { uint16_t reg; uint32_t value; };

/* 最高地址位为 16（设备树 qcom,highest-bank-bit），这里的写法是减去 13 */
#define BANK_BITS 3u

static const struct setting settings[] = {
  /* 总线放行，不使用受信任的地址范围 */
  {GPU_GBIF_HALT, 0}, {GPU_RBBM_GBIF_HALT, 0},
  {GPU_RBBM_SECVID_TSB_CNTL, 0}, {GPU_RBBM_SECVID_TSB_TRUSTED_BASE, 0}, {GPU_RBBM_SECVID_TSB_TRUSTED_BASE + 1, 0},
  {GPU_RBBM_SECVID_TSB_TRUSTED_SIZE, 0},
  /* 所有单元使用 64 位地址 */
  {GPU_CP_ADDR_MODE_CNTL, 1}, {GPU_VSC_ADDR_MODE_CNTL, 1}, {GPU_GRAS_ADDR_MODE_CNTL, 1}, {GPU_RB_ADDR_MODE_CNTL, 1},
  {GPU_PC_ADDR_MODE_CNTL, 1}, {GPU_HLSQ_ADDR_MODE_CNTL, 1}, {GPU_VFD_ADDR_MODE_CNTL, 1}, {GPU_VPC_ADDR_MODE_CNTL, 1},
  {GPU_UCHE_ADDR_MODE_CNTL, 1}, {GPU_SP_ADDR_MODE_CNTL, 1}, {GPU_TPL1_ADDR_MODE_CNTL, 1}, {GPU_RBBM_SECVID_TSB_ADDR_MODE_CNTL, 1},
  /* 时钟门控先关着 */
  {GPU_RBBM_CLOCK_CNTL, 0},
  /* 总线的读写并发数和优先级 */
  {GPU_GBIF_QSB_SIDE0, 0x00071620}, {GPU_GBIF_QSB_SIDE0 + 1, 0x00071620}, {GPU_GBIF_QSB_SIDE0 + 2, 0x00071620},
  {GPU_GBIF_QSB_SIDE0 + 3, 0x00071620}, {GPU_RBBM_GBIF_CLIENT_QOS_CNTL, 3},
  {GPU_RBBM_PERFCTR_GPU_BUSY_MASKED, 0xffffffff},
  /* 二级缓存（UCHE） */
  {GPU_UCHE_WRITE_RANGE_MAX, 0xffffffc0}, {GPU_UCHE_WRITE_RANGE_MAX + 1, 0x0001ffff}, {GPU_UCHE_TRAP_BASE, 0xfffff000},
  {GPU_UCHE_TRAP_BASE + 1, 0x0001ffff}, {GPU_UCHE_WRITE_THRU_BASE, 0xfffff000}, {GPU_UCHE_WRITE_THRU_BASE + 1, 0x0001ffff},
  {GPU_UCHE_FILTER_CNTL, 0x804}, {GPU_UCHE_CACHE_WAYS, 4},
  /* 命令处理器的内部队列 */
  {GPU_CP_ROQ_THRESHOLDS_2, 0x02000140}, {GPU_CP_ROQ_THRESHOLDS_1, 0x8040362c}, {GPU_CP_MEM_POOL_SIZE, 128},
  {GPU_PC_DBG_ECO_CNTL, 0x00300200},
  /* 访问不存在的寄存器时报错；性能计数器 */
  {GPU_CP_AHB_CNTL, 1}, {GPU_RBBM_PERFCTR_CNTL, 1}, {GPU_CP_PERFCTR_CP_SEL_0, 0},
  /* 压缩格式（UBWC）与内存的排列一致 */
  {GPU_RB_NC_MODE_CNTL, 1u << 11 | 1u << 4 | BANK_BITS << 1}, {GPU_TPL1_NC_MODE_CNTL, BANK_BITS << 1},
  {GPU_SP_NC_MODE_CNTL, 2u << 4 | BANK_BITS << 1}, {GPU_UCHE_MODE_CNTL, BANK_BITS << 21},
  /* 挂起检测 */
  {GPU_RBBM_INTERFACE_HANG_INT_CNTL, 1u << 30 | 0x1fffff},
  {GPU_UCHE_CLIENT_PF, 1},
  /* 双三次过滤的权重 */
  {GPU_TPL1_BICUBIC_WEIGHTS_TABLE_0, 0}, {GPU_TPL1_BICUBIC_WEIGHTS_TABLE_0 + 1, 0x3fe05ff4},
  {GPU_TPL1_BICUBIC_WEIGHTS_TABLE_0 + 2, 0x3fa0ebee}, {GPU_TPL1_BICUBIC_WEIGHTS_TABLE_0 + 3, 0x3f5193ed},
  {GPU_TPL1_BICUBIC_WEIGHTS_TABLE_0 + 4, 0x3f0243f0},
  /* 命令处理器用特权身份读取环形缓冲区和微码 */
  {GPU_CP_APRIV_CNTL, 0x6e},
  /* 用轮询，不使用中断 */
  {GPU_RBBM_INT_0_MASK, 0}, {GPU_RBBM_INT_CLEAR_CMD, 0xffffffff},
};

void gpu_core_setup(const struct gpu_io *io) {
  for (unsigned i = 0; i < sizeof settings / sizeof settings[0]; i++) io->write(io->cookie, settings[i].reg, settings[i].value);
}

void gpu_core_protect(const struct gpu_io *io) {
  enum { slots = 48, ranges = sizeof gpu_protected / sizeof gpu_protected[0] };
  _Static_assert(ranges <= slots, "保护区段太多");
  /* 开启保护，违反时报错，最后一段不限长度 */
  io->write(io->cookie, GPU_CP_PROTECT_CNTL, 1u | 1u << 1 | 1u << 3);
  for (unsigned i = 0; i < ranges; i++) {
    uint32_t value = (uint32_t)gpu_protected[i].hidden << 31 | (uint32_t)gpu_protected[i].more << 18 | gpu_protected[i].first;
    /* 不限长度的一段必须放在最后一个位置 */
    io->write(io->cookie, GPU_CP_PROTECT_0 + (i + 1 < ranges ? i : slots - 1), value);
  }
}

void gpu_core_gate_clocks(const struct gpu_io *io) {
#define X(name, reg, value) {reg, value},
  static const struct setting gates[] = {GPU_CLOCK_GATES(X)};
#undef X
  for (unsigned i = 0; i < sizeof gates / sizeof gates[0]; i++) io->write(io->cookie, gates[i].reg, gates[i].value);
  io->write(io->cookie, GPU_RBBM_CLOCK_CNTL, 0x8aa8aa82);
}

unsigned gpu_core_halt_bus(const struct gpu_io *io, void (*delay)(void *cookie, unsigned us)) {
  static const struct { uint16_t reg; uint8_t bit; } steps[3] = {{GPU_RBBM_GBIF_HALT, 1}, {GPU_GBIF_HALT, 1}, {GPU_GBIF_HALT, 2}};
  unsigned silent = 0;
  for (unsigned i = 0; i < 3; i++) {
    unsigned waited = 0;
    io->write(io->cookie, steps[i].reg, steps[i].bit);
    /* 紧跟在后面的一个寄存器是回应 */
    while (!(io->read(io->cookie, steps[i].reg + 1u) & steps[i].bit) && waited < 1000) { delay(io->cookie, 1); waited++; }
    if (waited == 1000) silent |= 1u << i;
  }
  return silent;
}

unsigned gpu_core_stop(const struct gpu_io *io, void (*delay)(void *cookie, unsigned us)) {
  io->write(io->cookie, GPU_RBBM_INT_0_MASK, 0);
  io->write(io->cookie, GPU_CP_SQE_CNTL, 3);
  return gpu_core_halt_bus(io, delay);
}

unsigned gpu_core_reset(const struct gpu_io *io, void (*delay)(void *cookie, unsigned us)) {
  unsigned silent = gpu_core_stop(io, delay);
  io->write(io->cookie, GPU_GBIF_HALT, 0);
  /* 读一次保证写入已经到达；复位至少保持 100 微秒 */
  io->write(io->cookie, GPU_RBBM_SW_RESET_CMD, 1);
  (void)io->read(io->cookie, GPU_RBBM_SW_RESET_CMD);
  delay(io->cookie, 101);
  io->write(io->cookie, GPU_RBBM_SW_RESET_CMD, 0);
  (void)io->read(io->cookie, GPU_RBBM_SW_RESET_CMD);
  delay(io->cookie, 1);
  /* 停住的单元会挡住总线的回应，复位之后它们已经清空，再问一次。还是没有回应就让它停在这里 */
  return silent ? gpu_core_stop(io, delay) : 0;
}

static unsigned log2_of(uint32_t value) {
  unsigned result = 0;
  while (value >>= 1) result++;
  return result;
}

void gpu_core_start(const struct gpu_io *io, const struct gpu_ring *ring, uint64_t microcode) {
  io->write(io->cookie, GPU_CP_SQE_INSTR_BASE, (uint32_t)microcode);
  io->write(io->cookie, GPU_CP_SQE_INSTR_BASE + 1, (uint32_t)(microcode >> 32));
  io->write(io->cookie, GPU_CP_RB_BASE, (uint32_t)ring->iova);
  io->write(io->cookie, GPU_CP_RB_BASE + 1, (uint32_t)(ring->iova >> 32));
  /* 缓冲区大小、每次读取 32 字节；读到的位置直接从寄存器取，不写回内存 */
  io->write(io->cookie, GPU_CP_RB_CNTL, log2_of(ring->size / 8) | 2u << 8 | 1u << 27);
  io->write(io->cookie, GPU_CP_SQE_CNTL, 1);
}

/* 命令头里每个字段都带一位奇校验 */
static uint32_t odd_parity(uint32_t value) {
  value ^= value >> 16;
  value ^= value >> 8;
  value ^= value >> 4;
  return ~(0x6996u >> (value & 15)) & 1;
}

int gpu_ring_packet(struct gpu_ring *ring, uint32_t read_pointer, uint32_t opcode, const uint32_t *payload, uint32_t count) {
  uint32_t total = ring->size / 4;
  if (opcode > 0x7f || count > 0x3fff || count + 1 >= total || read_pointer >= total) return 0;
  /* 留一个空位，用来区分满和空 */
  if ((read_pointer - ring->next - 1 + total) % total < count + 1) return 0;
  ring->words[ring->next] = 7u << 28 | count | odd_parity(count) << 15 | opcode << 16 | odd_parity(opcode) << 23;
  ring->next = (ring->next + 1) % total;
  for (uint32_t i = 0; i < count; i++) {
    ring->words[ring->next] = payload[i];
    ring->next = (ring->next + 1) % total;
  }
  return 1;
}

uint32_t gpu_ring_fence(struct gpu_ring *ring, uint32_t read_pointer) {
  uint32_t number = ring->fence + 1 ? ring->fence + 1 : 1;
  const uint32_t payload[4] = {GPU_EVENT_CACHE_FLUSH_TS, (uint32_t)ring->fence_iova, (uint32_t)(ring->fence_iova >> 32), number};
  if (!gpu_ring_packet(ring, read_pointer, GPU_OP_EVENT_WRITE, payload, 4)) return 0;
  return ring->fence = number;
}

int gpu_ring_me_init(struct gpu_ring *ring, uint32_t read_pointer) {
  /* 要设置的项目、三个硬件上下文、打开错误检测，其余不用 */
  static const uint32_t payload[8] = {0x2f, 3, 0x20000000, 0, 0, 0, 0, 0};
  return gpu_ring_packet(ring, read_pointer, GPU_OP_ME_INIT, payload, 8);
}
