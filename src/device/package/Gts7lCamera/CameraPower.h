// 相机部分的供电、时钟和引脚
#pragma once
#include "CameraService.h"
#include "../Common/Registers.h"
#include "Sensor.h"

// 只读：打印供电、总线、时钟和引脚现在的状态。不改动任何东西
void power_look();
// 打开相机的总供电、PLL、总线时钟、CCI 时钟和通往内存的带宽。可以重复调用，配对的 power_close 关掉时钟和总供电
bool power_open();                     // 失败时已经自己撤销，不用再调用 power_close
bool power_close();                    // 返回真表示总供电确认已经断开，相机硬件不可能再写内存
// 通往内存的带宽和时钟都已就绪，可以让硬件写内存
bool power_memory_ready();
// 接收一个镜头的画面需要的时钟：CSIPHY、CSID、IFE-lite
bool receiver_clocks(unsigned phy, bool on);

// 按厂商给出的顺序给传感器上电或断电
bool sensor_supply(const sensor &s, bool on);
