// 交给系统的相机服务，以及画面在内核和插件之间的轮换。画面从哪里来由 CameraSource 决定（合成的或真正的传感器）
#pragma once
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include "CameraAbi.h"

#define LOG(format, ...) IOLog("Gts7lCamera: " format "\n", ##__VA_ARGS__)

struct CameraSource {
  const char *name;
  void (*describe)(camera_info *info);
  // buffers 分配之后不再改变，所以可以长期映射给硬件。返回之后随时可以调用 camera_frame_done
  IOReturn (*start)(uint32_t stream, IOBufferMemoryDescriptor *const buffers[CAMERA_BUFFERS]);
  void (*stop)();                                    // 返回之后不再写缓冲区
  void (*exposure)(uint32_t lines, uint32_t gain, uint32_t rate);        // rate：每千秒多少帧
};

bool camera_publish(const CameraSource *source);     // 一个镜头也没有时不登记，返回假。失败时什么也不留下，可以再试
// 告诉插件哪些部分已经就绪，见 CameraAbi.h。again：有一部分读不出来，还没有结论。插件下次来问时先调用它一次，在插件自己的线程上，可以等；
// 它再看一遍，然后重新调用 camera_set_parts。已经有结论时填空，不再看
void camera_set_parts(uint32_t parts, void (*again)());

// 画面来源用下面两个函数轮换缓冲区。next 给出可以写的那个，busy 是除此之外还不能动的（硬件已经排队的），没有时填 -1
int camera_next_buffer(int busy);
void camera_frame_done(uint32_t buffer, uint64_t hostTime, uint32_t exposure, uint32_t gain, uint32_t rowBytes, uint32_t leastNs, uint32_t mostNs);
void camera_source_failed();                         // 不会再有画面了。使用者会收到错误，然后来停止
// 分配 CAMERA_BUFFERS 个缓冲区。已经有的不动；不够时这次分配的都还回去
bool camera_allocate(IOBufferMemoryDescriptor *buffers[CAMERA_BUFFERS], uint32_t bytes);

extern const CameraSource syntheticCamera;           // SyntheticCamera.cpp
extern const CameraSource sensorCamera;              // SensorCamera.cpp
void sensor_camera_check(unsigned level);
