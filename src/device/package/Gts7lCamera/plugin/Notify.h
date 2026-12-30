// 告诉 CMCapture 采集出了问题。它的反应由苹果的代码决定（对 CMCapture 的反汇编）：
// - 断流：放弃这个相机设备并通知应用，应用可以重新打开；
// - 照片失败：应用正在等的那次拍照得到一个错误，而不是一直等下去
#pragma once
#include "Apple.h"

enum notice { NOTICE_NO_FRAMES, NOTICE_PHOTO_FAILED };
// 在别的线程上按顺序发出，可以在任何地方调用。number：断流时是哪一次采集，照片失败时是第几张。
// 等到要发的时候，应用可能已经重新开始采集。迟到的断流通知会使系统放弃好好的新采集，所以发出之前再核对一次，过期的不发
void notify(CMBaseObjectRef stream, enum notice what, uint32_t number);
