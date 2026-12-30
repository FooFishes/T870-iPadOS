// 电源管理芯片的寄存器，只读。经 SPMI 仲裁器 v5 的观察通道，不影响其他使用者；没有写入的功能
#pragma once
#include "../Common/Registers.h"

class Spmi {
  Registers core, observer;

public:
  bool start();
  // 芯片 chip（设备树里 qcom,pm8150@0 的 0）上某个外设的读取通道，没有时返回 -1
  int channel(unsigned chip, unsigned peripheral);
  // 从通道读 1 到 4 个相邻的寄存器，低地址在低位
  bool read(int channel, uint8_t offset, unsigned count, uint32_t *value);
};
