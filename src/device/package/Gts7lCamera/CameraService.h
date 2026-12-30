// 交给系统的相机服务，以及画面在内核和插件之间的轮换。画面从哪里来由 CameraSource 决定（合成的或真正的传感器）
#pragma once
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include "CameraAbi.h"

#define LOG(format, ...) IOLog("Gts7lCamera: " format "\n", ##__VA_ARGS__)

struct CameraSource {
  const char *name;
  void (*describe)(camera_info *info);
  // buffers 已经清零。返回之后随时可以调用 camera_frame_done
  IOReturn (*start)(uint32_t stream, IOBufferMemoryDescriptor *const buffers[CAMERA_BUFFERS]);
  void (*stop)();                                    // 返回之后不再写缓冲区
  void (*exposure)(uint32_t lines, uint32_t gain);
};

bool camera_publish(const CameraSource *source);

// 画面来源用下面两个函数轮换缓冲区。next 给出可以写的那个，busy 是除此之外还不能动的（硬件已经排队的），没有时填 -1
int camera_next_buffer(int busy);
void camera_frame_done(uint32_t buffer, uint64_t hostTime, uint32_t exposure, uint32_t gain);

extern const CameraSource syntheticCamera;           // SyntheticCamera.cpp
