// 告诉 CMCapture 采集出了问题。它的反应由苹果的代码决定（对 CMCapture 的反汇编）：
// - 断流：放弃这个相机设备并通知应用，应用可以重新打开；
// - 照片失败：应用正在等的那次拍照得到一个错误，而不是一直等下去
#pragma once
#include "Apple.h"

enum notice { NOTICE_NO_FRAMES, NOTICE_PHOTO_FAILED };
void notify(CMBaseObjectRef stream, enum notice what);       // 在别的线程上发出，可以在任何地方调用
