// 把传感器的原始数据变成 NV12 画面。不调用系统函数，可以在电脑上测试
//
// 亮度：对拜耳图案做 [1 2 1] 的横竖平滑，无论像素落在哪种颜色上，结果都是（红 + 2 绿 + 蓝）/ 4，不需要插值补色。
// 色度：4:2:0 的每个色度点正好对应一组 2×2 的红绿绿蓝，直接用这一组算。所以全程没有单独的去马赛克步骤
#pragma once
#include <stdint.h>
#include "../CameraAbi.h"

struct develop_gains { uint32_t red, green, blue; };   // 以 256 为 1 倍

struct develop_stats {
  uint32_t red, green, blue;        // 去掉黑电平后的平均值，10 位
  uint32_t luma;                    // 平均亮度，10 位
  uint32_t bright;                  // 接近饱和的像素占多少，千分之几
};

struct develop {
  uint32_t width, height, row_bytes, bayer, black_level;   // 传感器的画面；row_bytes 可以逐帧修改
  uint32_t shrink;                  // 1：每组 2×2 变成一个像素，画面的宽和高减半
  uint8_t curve[1024];              // 线性 10 位到显示用的 8 位（0 到 255）
  uint16_t *lines;                  // 三行展开后的数据，由调用者给出 develop_scratch() 个字节
};

uint32_t develop_scratch(uint32_t width);
void develop_setup(struct develop *d, const struct camera_stream *s, uint16_t *scratch);

// 八百万像素的画面逐点计算太慢，预览也用不到，宽度超过 DEVELOP_FULL 时减半。减半之后每个像素都有自己的红绿蓝，比平滑更清楚
enum { DEVELOP_FULL = 2048 };

// 输出全范围的 NV12（BT.601），宽和高是 width >> shrink、height >> shrink。stats 可以为空
void develop_nv12(const struct develop *d, const uint8_t *raw, struct develop_gains gains, uint8_t *luma, uint32_t luma_row,
                  uint8_t *chroma, uint32_t chroma_row, struct develop_stats *stats);

struct picture { uint8_t *luma, *chroma; uint32_t width, height, luma_row, chroma_row; };
struct region { uint32_t x, y, width, height; };   // 源画面里的范围，都是偶数

enum { SCALE_FULL_RANGE = 1, SCALE_BGRA = 2 };     // 没有 SCALE_FULL_RANGE 时输出 16 到 235 的范围
// 裁剪并缩放到另一张画面。BGRA 时 to->luma 指向像素，to->chroma 不用
void scale_picture(const struct picture *from, struct region crop, const struct picture *to, unsigned flags);
