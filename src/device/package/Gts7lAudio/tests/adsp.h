// 模拟的 ADSP，mic_link_test.c 和 microphone_test.cpp 共用
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define BUFFER 0x110000000ull       // SMMU 编号的低 4 位是 1，在第 32 位以上；地址同 Microphone.cpp
#define PERIOD 1920u
#define PERIODS 8u

struct adsp {
  bool votes[2], clocks[4], format, started, mapped, open, device, routed, encoder, running;
  uint32_t queue[16], queued, filled;
  uint32_t refuse;                  // 对这个命令回答错误
};
// 处理一条命令，回答写在 out 里，返回它的长度，不回答时是 0
uint32_t dsp_receive(struct adsp *d, const uint8_t *p, uint32_t size, uint8_t *out);
// 写满排在最前面的一段，写出通知
uint32_t dsp_fill(struct adsp *d, uint8_t *out);
uint32_t dsp_reply(const uint8_t *request, uint8_t *out, uint32_t opcode, const uint32_t *words, uint32_t count);

static inline uint32_t u16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static inline uint32_t u32(const uint8_t *p) { return u16(p) | u16(p + 2) << 16; }
static inline void w16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void w32(uint8_t *p, uint32_t v) { w16(p, v); w16(p + 2, v >> 16); }

#ifdef __cplusplus
}
#endif
