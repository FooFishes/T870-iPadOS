// 接收一个镜头的数据并写进内存：CSIPHY（电信号）→ CSID（解出图像行）→ IFE-lite 的直写通道（不做任何处理）→ 内存
#pragma once
#include "CameraPower.h"
#include "CameraLogic.h"

struct ReceiverInput {
  uint32_t width, height;
  unsigned phy, lanes, settle;
  bool generator;                // 用 CSID 自带的测试数据，不需要传感器
};

// 让相机硬件能访问这些缓冲区。映射一直保留，只在第一次调用时建立
bool receiver_memory(IOBufferMemoryDescriptor *const *buffers, unsigned count);
bool receiver_start(const ReceiverInput &input, int first, int second);
void receiver_stop(const ReceiverInput &input);
void receiver_queue(int buffer);                       // 补充一个空缓冲区
bool receiver_frame_done();                            // 自上次调用以来写完了一帧
void receiver_log(const char *when);                   // 错误状态
