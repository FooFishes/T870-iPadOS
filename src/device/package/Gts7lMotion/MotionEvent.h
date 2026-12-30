// 把传感器读数换成苹果的单位，判断设备方向，并编成内核 IOHIDEvent::withBytes 接受的字节。不访问硬件
//
// 布局来自苹果公开的 IOHIDFamily 源码（IOHIDEventData.h），长度和字段位置对照过 21H461 的内核缓存：
//   前 28 字节是时间、来源、选项、属性长度和事件个数，后面依次是事件。第一个是主事件，其余是它的子事件。
//   每个事件以长度、类型、选项、层级开头，共 16 字节
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "MotionSample.h"

#ifdef __cplusplus
extern "C" {
#endif

// 苹果的方向编号，也就是厂商用法 0xFF0C 页里的用法。“左横屏”指设备逆时针转了 90 度，顶边朝左
enum motion_facing {
  FACING_UNKNOWN = 0, FACING_PORTRAIT = 0x65, FACING_UPSIDE_DOWN = 0x66, FACING_LANDSCAPE_LEFT = 0x67,
  FACING_LANDSCAPE_RIGHT = 0x68, FACING_UP = 0x69, FACING_DOWN = 0x6A
};

enum { MOTION_EVENT_SIZE = 108 };   // 最长的一种
enum { FIXED_ONE = 65536 };

// 单精度浮点数的原始位乘以 scale / 2^20，得到 16.16 定点数。超出范围时取最大值，非数为 0
int32_t motion_fixed(uint32_t bits, int32_t scale);

// 换成苹果的单位和符号：加速度用 g，平放、屏幕朝上时为 (0, 0, -1)；角速度用弧度每秒；磁场用微特斯拉；光线用勒克斯
void motion_convert(enum motion_kind kind, const uint32_t value[3], int32_t fixed[3]);

// 编好的长度
size_t motion_encode_vector(enum motion_kind kind, const int32_t fixed[3], uint32_t sequence, uint64_t time, uint8_t out[MOTION_EVENT_SIZE]);
size_t motion_encode_light(uint32_t lux, uint64_t time, uint8_t out[MOTION_EVENT_SIZE]);
size_t motion_encode_facing(enum motion_facing facing, uint64_t time, uint8_t out[MOTION_EVENT_SIZE]);

// 由重力判断方向。苹果的设备由协处理器完成这一步，这里在内核里做
struct motion_detector {
  int32_t gravity[3];                      // 平滑后的重力，单位 g
  enum motion_facing facing, candidate;
  uint64_t last, since;                    // 上一个样本的时间；候选方向从什么时候开始成立
  bool started;
};
// time 的单位是毫秒。方向变化时返回新的方向，否则返回 FACING_UNKNOWN
enum motion_facing motion_detect(struct motion_detector *d, const int32_t gravity[3], uint64_t time);

#ifdef __cplusplus
}
#endif
