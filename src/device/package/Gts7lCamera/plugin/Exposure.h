// 自动曝光和自动白平衡。传感器只会按给定的行数和增益拍，亮度和颜色都由这里决定。不调用系统函数，可以在电脑上测试
#pragma once
#include <stdint.h>
#include "Develop.h"

struct exposure {
  struct camera_stream limits;
  uint32_t lines, gain;             // 现在要求传感器使用的值，gain 以 32 为 1 倍
  struct develop_gains balance;
  uint32_t settled;                 // 连续多少帧不需要调整
  uint32_t wait;                    // 新的值过几帧才生效，这期间不再调整
};

enum { EXPOSURE_TARGET = 170 };     // 线性 10 位的平均亮度，经过显示曲线约为 112

void exposure_setup(struct exposure *e, const struct camera_stream *s);

// 用一帧的统计更新。返回真表示行数或增益变了，要告诉传感器。stats 是乘过 e->balance 之后的
int exposure_update(struct exposure *e, const struct develop_stats *stats);
