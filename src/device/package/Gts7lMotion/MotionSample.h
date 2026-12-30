// 传感器驱动把读数交给 iPadOS 的接口。读数从哪里来（SLPI 或测试）与这里无关
//
// 坐标轴以竖屏为准，与 1600x2560 的帧缓冲方向相同：x 向右，y 向上，z 从屏幕指向使用者。
// 符号与 Android 相同：平放在桌上、屏幕朝上时，加速度计的读数是 (0, 0, +9.81)。换成苹果的约定由这个包完成
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum motion_kind {
  MOTION_ACCELEROMETER,   // 米每二次方秒，包含重力
  MOTION_GYROSCOPE,       // 弧度每秒，右手方向为正
  MOTION_MAGNETOMETER,    // 微特斯拉，已校准
  MOTION_LIGHT,           // 勒克斯，只用 value[0]
  MOTION_KINDS
};

// value 是三个单精度浮点数的原始位（IEEE 754）。内核编译时禁用了浮点寄存器，不能直接传 float；
// 传感器的消息里本来就是这四个字节，原样放进来即可。time 是测量时的 mach_absolute_time。
// 可以在任何线程里调用，不能在中断里。gts7l-motion 没有打开时什么也不做
void gts7l_motion_sample(enum motion_kind kind, const uint32_t value[3], uint64_t time);

// 系统现在希望每隔多少微秒收到一个读数，0 表示没有程序需要，传感器可以停下。随时会变，隔一两秒看一次就够。
// 有程序需要屏幕方向时，加速度计至少 50000：方向由它判断
uint32_t gts7l_motion_interval(enum motion_kind kind);

#ifdef __cplusplus
}
#endif
