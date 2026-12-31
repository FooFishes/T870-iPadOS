// 电源管理芯片的寄存器，经 SPMI 仲裁器 v5。读取用观察通道，不影响其他使用者；写入是另一个类，只有确实要写的地方才用
#pragma once
#include "../Common/Registers.h"

class Spmi {
  Registers core, observer;
  uint32_t refusal = 0;

public:
  bool start();
  // 芯片 chip（设备树里 qcom,pm8150@0 的 0）上某个外设的读取通道，没有时返回 -1
  int channel(unsigned chip, unsigned peripheral);
  // 从通道读 1 到 4 个相邻的寄存器，低地址在低位
  bool read(int channel, uint8_t offset, unsigned count, uint32_t *value);
  uint32_t refused() const { return __atomic_load_n(&refusal, __ATOMIC_RELAXED); }   // 最近一次没有读成时仲裁器的答复，0 是没有答复
};

// 写一个外设的寄存器。能写哪些地址由使用者自己限制，写完要读回来核对
class SpmiWriter {
  Registers port;

public:
  // 同一个外设可能对应几个通道，只有归应用处理器所有的那个可以写。没有时返回 false
  bool open(unsigned chip, unsigned peripheral);
  // 写 1 到 4 个相邻的寄存器，低位在低地址。返回仲裁器有没有确认
  bool write(uint8_t offset, unsigned count, uint32_t value);
};
