// 自动曝光和自动白平衡。传感器只会按给定的行数和增益拍，亮度和颜色都由这里决定。不调用系统函数，可以在电脑上测试
#pragma once
#include <stdint.h>
#include "Develop.h"

struct exposure {
  struct camera_stream limits;
  uint32_t lines, gain;             // 现在要求传感器使用的值，gain 以 32 为 1 倍
  uint32_t longest;                 // 允许的最多行数。超过 limits.exposure_max 时传感器会降低帧率
  uint32_t digital;                 // 传感器已经到头时，转换画面时再乘的倍数，以 256 为 1 倍
  struct develop_gains balance;
  uint32_t settled;                 // 连续多少帧不需要调整
  uint32_t wait;                    // 新的值过几帧才生效，这期间不再调整
  uint32_t balanced;                // 白平衡已经走到位，或者暗到算不出来
};

enum { EXPOSURE_TARGET = 170 };     // 线性 10 位的平均亮度，经过显示曲线约为 112

// 暗处可以把帧率降到 rate（每千秒多少帧）来延长曝光，最低每秒 15 帧
void exposure_slowest(struct exposure *e, uint32_t rate);
// 转换画面时使用的增益：白平衡乘以数字增益
struct develop_gains exposure_gains(const struct exposure *e);
void exposure_setup(struct exposure *e, const struct camera_stream *s);

// 用一帧的统计更新。返回真表示行数或增益变了，要告诉传感器。stats 是乘过 exposure_gains 之后的。
// 行数超过允许的最多行数时马上缩短，不管亮度是否合适，也不等上一次调整生效
int exposure_update(struct exposure *e, const struct develop_stats *stats);
