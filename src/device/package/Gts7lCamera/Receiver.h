// 接收一个镜头的数据并写进内存：CSIPHY（电信号）→ CSID（解出图像行）→ IFE-lite 的直写通道（不做任何处理）→ 内存
#pragma once
#include "CameraPower.h"
#include "CameraLogic.h"

struct ReceiverInput {
  uint32_t width, height;
  unsigned phy, lanes, settle;
  bool generator;                // 用 CSID 自带的测试数据，不需要传感器
};

// 让相机硬件能访问这些缓冲区。每次打开相机都要调用：映射一直保留，这里只核对它还在，缺了哪一部分就补上。先调用 receiver_rest，正在写的时候不能改。
// 映射表只建一次，所以每次都要给同一组缓冲区
bool receiver_memory(IOBufferMemoryDescriptor *const *buffers, unsigned count);
bool receiver_start(const ReceiverInput &input, int first, int second);
// 停下。frameMs：一帧最长多少毫秒，要等正在写的一帧写完。返回假表示复位没有得到确认，硬件可能还在写，这时不能重新开始
bool receiver_stop(const ReceiverInput &input, unsigned frameMs);
// 上次停止没有得到确认时，再复位一次。返回假：还是不能确定，缓冲区不能动。要先打开供电和总线时钟
bool receiver_rest(unsigned phy);
void receiver_unpowered();                             // 总供电确认断开过，不可能还在写
void receiver_queue(int buffer);                       // 补充一个空缓冲区
bool receiver_frame_done();                            // 自上次调用以来写完了一帧
void receiver_log(const char *when);                   // 错误状态
