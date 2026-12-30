// 相机部分的供电、时钟和引脚
#pragma once
#include "CameraService.h"
#include "../Common/Registers.h"
#include "Sensor.h"

// 只读：打印供电、总线、时钟和引脚现在的状态。不改动任何东西
void power_look();
// 打开相机的总供电、PLL、总线时钟、CCI 时钟。可以重复调用，配对的 power_close 关掉时钟和总供电
bool power_open();
void power_close();
// 为写内存申请带宽，加在屏幕已有的上面；关闭时恢复原来的数值
bool power_memory(bool on);
// 接收一个镜头的画面需要的时钟：CSIPHY、CSID、IFE-lite
bool receiver_clocks(unsigned phy, bool on);

// 按厂商给出的顺序给传感器上电或断电
bool sensor_supply(const sensor &s, bool on);
