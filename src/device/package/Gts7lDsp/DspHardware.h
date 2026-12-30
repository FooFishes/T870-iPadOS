// 启动协处理器要碰的硬件：公共内存、处理器之间的中断、供电请求、安全世界。每一步都先写日志
#pragma once
#include "DspImage.h"
#include "ProcessState.h"
#include "SharedMemory.h"

namespace dsp {

// 一颗协处理器的固定数据，来自平板的设备树（qcom,ssc@5c00000 和 qcom,lpass@17300000）
struct Facts {
  const char *name;                    // 也是告诉 AOP 的名字
  unsigned pas, host, client;          // 在安全世界、公共内存、中断控制器里的编号
  uint64_t region; uint32_t regionBytes;
  unsigned crash, sleep;               // 公共内存里的编号：它出错时留下的文字、它的睡眠统计（Linux 的 qcom_stats.c）
  unsigned node;                       // 在消息网络里的编号
  bool sensorSupply;                   // 传感器的 1.8 V 供电由这颗处理器使用
  const uint8_t *firmware, *firmwareEnd;
  struct process_domain processes[2];  // 它里面固定的进程，第一个是我们要用的，第二个是它的系统
  bool locator;                        // 它要向我们查询服务在哪个进程里，见 DspLink.cpp
};

enum Signal : unsigned { signalLink = 0, signalState = 2 };   // GLINK 和 SMP2P 各用一个中断信号

extern struct smem shared;
bool openShared();                                            // 只读
// 在公共内存里新建一项或者找到已有的一项，返回它的内容，失败时返回 nullptr
volatile uint32_t *sharedItem(unsigned host, unsigned item, uint32_t size, bool create, uint32_t *length);

bool openInterrupts(void (*arrived)(unsigned client, unsigned signal));   // arrived 在中断里运行
void listen(unsigned client, unsigned signal);
void kick(unsigned client, unsigned signal);

void logPower(const Facts &facts);                            // 只读
void logSensorSupply(const char *when);                       // 只读
bool requestPower(const Facts &facts);                        // 失败时已经撤销
void releasePower(const Facts &facts);                        // 处理器自己接管供电之后，或者没能启动
bool startProcessor(const Facts &facts);
}  // namespace dsp
