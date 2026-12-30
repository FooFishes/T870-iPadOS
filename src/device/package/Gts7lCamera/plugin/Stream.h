// 一个镜头（FigCaptureStream 对象）
#pragma once
#include "Apple.h"

// 向系统声明的画面大小。各个传感器的实际大小不同，由插件缩放到这里，这样系统里的格式表（profile.py）只需要一份
enum { NATIVE_WIDTH = 1920, NATIVE_HEIGHT = 1440, NATIVE_RATE = 30 };

OSStatus stream_create(uint32_t index, CMBaseObjectRef *out);
OSStatus stream_stop(CMBaseObjectRef stream);          // 没有在采集时什么也不做
