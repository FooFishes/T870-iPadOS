// 合成的传感器画面：不接触硬件，格式与真实数据完全相同，用来测试内核到相机应用的整条路。只用整数
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct pattern_format { uint32_t width, height, row_bytes, bayer, black_level; };   // width 是 4 的倍数，height 是偶数

enum { PATTERN_BARS = 8 };
extern const uint16_t pattern_colours[PATTERN_BARS][3];   // 八条彩条的红绿蓝，线性，0 到 1000

// 彩条，下方一条从黑到白的渐变，加上一个随 tick 移动的白色方块。brightness 以 256 为 1 倍，模拟曝光
void pattern_draw(const struct pattern_format *f, uint32_t tick, uint32_t brightness, uint8_t *out);

// 方块在这个 tick 的左上角和边长，供测试核对
void pattern_square(const struct pattern_format *f, uint32_t tick, uint32_t *x, uint32_t *y, uint32_t *side);

#ifdef __cplusplus
}
#endif
