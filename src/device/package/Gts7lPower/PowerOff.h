// 关机时 PS_HOLD 的作用，见 PowerOff.cpp
#pragma once
#include "Spmi.h"

// number 是 PM8150 的 PON 外设的通道
void powerOffStart(Spmi *spmi, int number);
// 每次读电源芯片之前调用。返回 false 表示即将断电，不要再读；返回 true 时读完要调用 pmicLeave
bool pmicEnter();
void pmicLeave();
