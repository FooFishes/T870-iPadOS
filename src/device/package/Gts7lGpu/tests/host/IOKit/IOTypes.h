// 只供电脑上的测试使用：代替内核头文件里用到的几个定义
#pragma once
#include <stdint.h>
typedef int IOReturn;
enum : int { kIOReturnSuccess = 0, kIOReturnError = -1, kIOReturnNoMemory = -2, kIOReturnNoResources = -3, kIOReturnBadArgument = -4, kIOReturnUnsupported = -5,
             kIOReturnIOError = -6, kIOReturnBusy = -7, kIOReturnTimeout = -8, kIOReturnNotReady = -9 };
