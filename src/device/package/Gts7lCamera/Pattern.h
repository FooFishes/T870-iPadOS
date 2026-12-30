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

// 噪点。真实传感器的噪点由两部分组成：读出电路的，与亮度无关；光子的，方差与亮度成正比。两个数都以 10 位数值的平方计
struct pattern_noise { int8_t sample[1 << 14]; uint16_t strength[1024]; };
// 后置镜头在暗处的情况（v162：模拟增益 16 倍，再乘数字增益 4 倍），按这类 1.12 微米像素估计：饱和约 5000 个电子，读出噪声 2 个电子。
// 于是 1 个电子约 12，读出 24² = 576，光子每单位亮度 12。真实画面每四个像素合成一个，噪点剩 1/2；合成画面走的是平滑，剩 3/8，所以方差再乘 16/9
enum { NOISE_READ = 1024, NOISE_LIGHT = 21 };
// 只在开始时算一次。种子相同，结果就相同
void noise_setup(struct pattern_noise *n, uint32_t black_level, uint32_t read, uint32_t light, uint32_t seed);
// 加到已经画好的画面上。每个 tick、每一行从随机数表的不同位置取，所以每帧都不同
void noise_add(const struct pattern_noise *n, const struct pattern_format *f, uint32_t tick, uint8_t *picture);

#ifdef __cplusplus
}
#endif
