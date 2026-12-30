/* SPDX-License-Identifier: MIT */
/* Adreno 650 图形核心的初始化：寄存器设置和命令处理器（CP）的第一批命令。
 * 只通过回调访问寄存器，可以在电脑上测试。寄存器的顺序和取值依据 Linux v6.6 的 a6xx_gpu.c，
 * 地址与 Mesa 的 a6xx.xml 逐个核对（tests/gpu_core_test.c）。 */
#ifndef GTS7L_GPU_CORE_H
#define GTS7L_GPU_CORE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* 寄存器编号，以 4 字节为单位，从 GPU 寄存器区的开头算起 */
enum {
  GPU_RBBM_GBIF_CLIENT_QOS_CNTL = 0x0011, GPU_RBBM_GBIF_HALT = 0x0016, GPU_RBBM_INTERFACE_HANG_INT_CNTL = 0x001f,
  GPU_RBBM_INT_CLEAR_CMD = 0x0037, GPU_RBBM_INT_0_MASK = 0x0038, GPU_RBBM_SW_RESET_CMD = 0x0043, GPU_RBBM_CLOCK_CNTL = 0x00ae, GPU_RBBM_INT_0_STATUS = 0x0201,
  GPU_RBBM_STATUS = 0x0210, GPU_RBBM_STATUS3 = 0x0213, GPU_RBBM_PERFCTR_CP_0 = 0x0400, GPU_RBBM_PERFCTR_CNTL = 0x0500, GPU_RBBM_PERFCTR_GPU_BUSY_MASKED = 0x050b,
  GPU_CP_RB_BASE = 0x0800, GPU_CP_RB_CNTL = 0x0802, GPU_CP_RB_RPTR_ADDR = 0x0804, GPU_CP_RB_RPTR = 0x0806, GPU_CP_RB_WPTR = 0x0807,
  GPU_CP_SQE_CNTL = 0x0808, GPU_CP_HW_FAULT = 0x0821, GPU_CP_INTERRUPT_STATUS = 0x0823, GPU_CP_PROTECT_STATUS = 0x0824, GPU_CP_PROTECT_CNTL = 0x084f, GPU_CP_PROTECT_0 = 0x0850,
  GPU_CP_STATUS_1 = 0x0825, GPU_CP_SQE_INSTR_BASE = 0x0830, GPU_CP_ADDR_MODE_CNTL = 0x0842, GPU_CP_APRIV_CNTL = 0x0844,
  GPU_CP_ROQ_THRESHOLDS_1 = 0x08c1, GPU_CP_ROQ_THRESHOLDS_2 = 0x08c2, GPU_CP_MEM_POOL_SIZE = 0x08c3, GPU_CP_PERFCTR_CP_SEL_0 = 0x08d0,
  GPU_CP_SQE_STAT_ADDR = 0x0908, GPU_CP_SQE_STAT_DATA = 0x0909, GPU_CP_IB1_BASE = 0x0928, GPU_CP_IB1_REM_SIZE = 0x092a,
  GPU_CP_ALWAYS_ON_COUNTER = 0x0980, GPU_CP_AHB_CNTL = 0x098d, GPU_VSC_ADDR_MODE_CNTL = 0x0c01, GPU_UCHE_ADDR_MODE_CNTL = 0x0e00,
  GPU_UCHE_MODE_CNTL = 0x0e01, GPU_UCHE_WRITE_RANGE_MAX = 0x0e05, GPU_UCHE_WRITE_THRU_BASE = 0x0e07, GPU_UCHE_TRAP_BASE = 0x0e09,
  GPU_UCHE_CACHE_WAYS = 0x0e17, GPU_UCHE_FILTER_CNTL = 0x0e18, GPU_UCHE_CLIENT_PF = 0x0e19, GPU_GBIF_QSB_SIDE0 = 0x3c03,
  GPU_GBIF_HALT = 0x3c45, GPU_GRAS_ADDR_MODE_CNTL = 0x8601, GPU_RB_ADDR_MODE_CNTL = 0x8e05, GPU_RB_NC_MODE_CNTL = 0x8e08,
  GPU_VPC_ADDR_MODE_CNTL = 0x9601, GPU_PC_DBG_ECO_CNTL = 0x9e00, GPU_PC_ADDR_MODE_CNTL = 0x9e01, GPU_VFD_ADDR_MODE_CNTL = 0xa601,
  GPU_SP_ADDR_MODE_CNTL = 0xae01, GPU_SP_NC_MODE_CNTL = 0xae02, GPU_TPL1_ADDR_MODE_CNTL = 0xb601, GPU_TPL1_NC_MODE_CNTL = 0xb604,
  GPU_TPL1_BICUBIC_WEIGHTS_TABLE_0 = 0xb608, GPU_HLSQ_ADDR_MODE_CNTL = 0xbe05, GPU_RBBM_SECVID_TSB_TRUSTED_BASE = 0xf800,
  GPU_RBBM_SECVID_TSB_TRUSTED_SIZE = 0xf802, GPU_RBBM_SECVID_TSB_CNTL = 0xf803, GPU_RBBM_SECVID_TSB_ADDR_MODE_CNTL = 0xf810,
};

/* 命令的操作码（adreno_pm4.xml） */
enum { GPU_OP_NOP = 0x10, GPU_OP_WAIT_MEM_WRITES = 0x12, GPU_OP_WAIT_FOR_IDLE = 0x26, GPU_OP_WAIT_REG_MEM = 0x3c, GPU_OP_MEM_WRITE = 0x3d, GPU_OP_EVENT_WRITE = 0x46, GPU_OP_ME_INIT = 0x48, GPU_OP_SET_SECURE_MODE = 0x66,
       GPU_OP_MEM_TO_MEM = 0x73 };
/* CACHE_FLUSH_TS 事件：冲刷缓存之后写入命令里给的编号，作为“做完了”的标志。
   不能加上第 30 位（TIMESTAMP）：那样 GPU 写的是 64 位时间戳，不是编号 */
#define GPU_EVENT_CACHE_FLUSH_TS 4u
/* 未注册的寄存器访问、CP 出错、总线错误、挂起等中断状态位 */
#define GPU_INT_ERRORS 0x0a80015eu

struct gpu_io {
  void *cookie;
  uint32_t (*read)(void *cookie, uint32_t reg);
  void (*write)(void *cookie, uint32_t reg, uint32_t value);
};

/* 图形核心刚通电、命令处理器还没有启动时的设置。时钟门控、寄存器保护和中断在这一步都关着 */
void gpu_core_setup(const struct gpu_io *io);
/* 不让命令访问管理用的寄存器（微码地址、中断、总线、安全设置等）。违反时命令处理器停下并报错 */
void gpu_core_protect(const struct gpu_io *io);
/* 让空闲的单元自动停掉时钟，减少发热。调用者要先停下着色器的时钟（GMU 的 GX_SPTPRAC_CLOCK_CONTROL） */
void gpu_core_gate_clocks(const struct gpu_io *io);

/* 环形缓冲区。size 是 2 的幂，以字节计；words 是 CPU 看到的地址，iova 是 GPU 看到的地址 */
struct gpu_ring {
  volatile uint32_t *words;
  uint64_t iova;
  uint32_t size, next, fence;     /* next：下一个要写的位置；fence：已经发出的最后一个编号 */
  uint64_t fence_iova;
};
/* 让总线停止接受新的请求，并等已经发出的完成，顺序同 Linux 的 a6xx_bus_clear_pending_transactions。
   返回没有回应的步骤（位 0 到 2），0 表示都停下了。之后由 gpu_core_setup 或 gpu_core_reset 恢复 */
unsigned gpu_core_halt_bus(const struct gpu_io *io, void (*delay)(void *cookie, unsigned us));
/* 不再执行命令、不再产生中断，并停下总线。返回值同上。用于放弃使用图形核心 */
unsigned gpu_core_stop(const struct gpu_io *io, void (*delay)(void *cookie, unsigned us));
/* 停下命令处理器和总线，再复位图形核心。返回 0 表示总线确认过没有在途的访问，之后从 gpu_core_setup 重新开始。
   返回其他值表示复位以后总线仍然没有回应：不能证明旧的访问已经结束，图形核心保持停止，它用过的内存都不能再动 */
unsigned gpu_core_reset(const struct gpu_io *io, void (*delay)(void *cookie, unsigned us));
/* 比 full 低 fewer 档，最低是 1 档（0 档是关闭）。fewer 不大于 0 时就是 full */
static inline unsigned gpu_reduced_speed(unsigned full, int fewer) {
  return fewer <= 0 ? full : (unsigned)fewer < full ? full - (unsigned)fewer : 1;
}
/* 写入微码、环形缓冲区的地址并启动命令处理器 */
void gpu_core_start(const struct gpu_io *io, const struct gpu_ring *ring, uint64_t microcode);
/* 把命令放进环形缓冲区，不通知 GPU。空间不足或参数不对时返回 0，什么也不写。read_pointer 是 CP 当前读到的位置 */
int gpu_ring_packet(struct gpu_ring *ring, uint32_t read_pointer, uint32_t opcode, const uint32_t *payload, uint32_t count);
/* 追加一个完成标志，返回它的编号；空间不足时返回 0 */
uint32_t gpu_ring_fence(struct gpu_ring *ring, uint32_t read_pointer);
/* 命令处理器的初始化命令 */
int gpu_ring_me_init(struct gpu_ring *ring, uint32_t read_pointer);
#ifdef __cplusplus
}
#endif
#endif
