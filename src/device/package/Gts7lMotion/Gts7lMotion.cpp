// SPDX-License-Identifier: MIT
// SM-T870 的方向、运动和光线读数，交给 iPadOS。正在编写，接口先定下来，供传感器驱动使用
#include "MotionSample.h"

extern "C" void gts7l_motion_sample(enum motion_kind, const uint32_t[3], uint64_t) {}

// 由 Gts7lPlatform 在 bsd_init 里调用
extern "C" void gts7l_motion_start(void) {}
