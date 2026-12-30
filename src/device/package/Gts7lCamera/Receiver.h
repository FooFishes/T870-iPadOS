// 接收一个镜头的数据并写进内存：CSIPHY（电信号）→ CSID（解出图像行）→ IFE-lite 的直写通道（不做任何处理）→ 内存
#pragma once
#include "CameraPower.h"
#include "CameraLogic.h"

struct ReceiverInput {
  uint32_t width, height;
  unsigned phy, lanes, settle;
  bool generator;                // 用 CSID 自带的测试数据，不需要传感器
};

// 让相机硬件能访问这些缓冲区。映射一直保留，成功之后不再重复。失败后可以再调用，已经做好的部分不会重做
bool receiver_memory(IOBufferMemoryDescriptor *const *buffers, unsigned count);
bool receiver_start(const ReceiverInput &input, int first, int second);
// 停下。frameMs：一帧最长多少毫秒，要等正在写的一帧写完。返回假表示复位没有得到确认，这时不能重新开始
bool receiver_stop(const ReceiverInput &input, unsigned frameMs);
void receiver_queue(int buffer);                       // 补充一个空缓冲区
bool receiver_frame_done();                            // 自上次调用以来写完了一帧
void receiver_log(const char *when);                   // 错误状态
