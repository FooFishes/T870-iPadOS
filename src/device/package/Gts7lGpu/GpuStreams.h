/* SPDX-License-Identifier: MIT */
/* GPU 自己的 SMMU（0x3da0000）的登记表：为一个 stream 选择位置、算出要写的值。只做计算，不访问硬件。 */
#ifndef GTS7L_GPU_STREAMS_H
#define GTS7L_GPU_STREAMS_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define GPU_SMR_VALID (1u << 31)
#define GPU_S2CR_TRANSLATE 0u
#define GPU_S2CR_BYPASS (1u << 16)
#define GPU_S2CR_FAULT (2u << 16)
#define GPU_S2CR_TYPE (3u << 16)

static inline uint32_t gpu_smr(uint16_t id, uint16_t mask) { return GPU_SMR_VALID | (uint32_t)mask << 16 | id; }
static inline uint32_t gpu_s2cr(unsigned bank) { return GPU_S2CR_TRANSLATE | (bank & 0xff); }

/* 登记项 smr 是否会匹配 id/mask 所代表的某个 stream */
int gpu_smr_overlaps(uint32_t smr, uint16_t id, uint16_t mask);
/* 返回可以使用的位置：已有完全相同的登记就用它，否则用第一个空位。
 * 被别的登记部分覆盖时返回 -1（两项同时匹配会出错），没有空位时返回 -2。 */
int gpu_stream_slot(const uint32_t *smr, unsigned count, uint16_t id, uint16_t mask);
/* bank 是否还有别的有效登记在用（slot 除外） */
int gpu_bank_in_use(const uint32_t *smr, const uint32_t *s2cr, unsigned count, unsigned bank, int slot);
#ifdef __cplusplus
}
#endif
#endif
