// 关机时 PS_HOLD 的作用，见 PowerOff.cpp
#pragma once
#include "Spmi.h"

// channel 是 PM8150 的 PON 外设的通道
void powerOffStart(Spmi *spmi, int channel);
// 即将断电，不要再读 PON
bool powerOffStopping();
