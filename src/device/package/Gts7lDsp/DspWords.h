// 小工具：按小端读写字节，以及和其他处理器共用内存时的顺序保证
#pragma once
#include <stddef.h>
#include <stdint.h>

static inline uint32_t dsp_get16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static inline uint32_t dsp_get32(const uint8_t *p) { return dsp_get16(p) | dsp_get16(p + 2) << 16; }
static inline uint64_t dsp_get64(const uint8_t *p) { return dsp_get32(p) | (uint64_t)dsp_get32(p + 4) << 32; }
static inline void dsp_put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void dsp_put32(uint8_t *p, uint32_t v) { dsp_put16(p, v); dsp_put16(p + 2, v >> 16); }
static inline void dsp_put64(uint8_t *p, uint64_t v) { dsp_put32(p, (uint32_t)v); dsp_put32(p + 4, (uint32_t)(v >> 32)); }

// 前面的写入对其他处理器可见之后，才进行后面的访问
static inline void dsp_barrier(void) {
#if defined(__aarch64__) && defined(__APPLE__)
  __asm__ volatile("dsb sy" ::: "memory");
#else
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}
