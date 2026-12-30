// SM8250 的 I2C 总线（GENI 串行引擎）。触摸芯片和电量计各用 QUP 0 号组里的一条，手写笔用 2 号组里的一条。
//
// 这个引擎的寄存器收发方式被固件关掉了，数据只能由引擎自己的 DMA 搬运。不使用中断，完成状态靠轮询。
// 寄存器、时钟和引脚的编号来自 Linux 的 geni-se.h、i2c-qcom-geni.c、gcc-sm8250.c 和 pinctrl-sm8250.c。
#pragma once
#include <IOKit/IOBufferMemoryDescriptor.h>
#include "../Common/Registers.h"

class I2cBus {
public:
  struct Settings {
    uint64_t engine;
    unsigned sourceConfig, clockStatus, clockVote;   // 引擎时钟在 GCC 里的位置，相对这一组的时钟页；clockVote 是开关的位号
    unsigned pins[2];                                // 数据、时钟
    int interrupt;                                   // 外设的中断输出接在哪个引脚（在引脚控制器的北区），-1 表示不用
    unsigned group = 0;                              // QUP 的组号，0 或 2
  };

private:
  const Settings settings;
  Registers engine, interruptPin;
  IOBufferMemoryDescriptor *buffer = nullptr;
  uint8_t *bytes = nullptr;
  uint64_t physical = 0;

  bool prepare();
  bool openClocks();
  bool configurePins();
  bool message(uint8_t address, bool read, unsigned length, bool more);
  void recover();

public:
  static constexpr unsigned limit = 256;    // 一次传输最多的字节数
  uint32_t lastError = 0;                   // 失败时引擎的中断状态

  constexpr explicit I2cBus(const Settings &s) : settings(s) {}

  bool start();
  // 先写 out，再读 in（长度可以为 0），中间不释放总线
  bool transfer(uint8_t address, const uint8_t *out, unsigned outLength, uint8_t *in, unsigned inLength);
  // 只读，不先写寄存器号
  bool receive(uint8_t address, uint8_t *in, unsigned length);
  // 上次调用之后，中断引脚有没有出现过下降沿
  bool takeInterrupt();
};
