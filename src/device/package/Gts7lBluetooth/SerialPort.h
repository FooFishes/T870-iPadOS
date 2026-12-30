// SM8250 的 QUP 0 号组 6 号引擎，用作蓝牙芯片的串口：4 线，8 位，无校验，硬件流控。
// 和同组的 I2C 总线一样，数据只能由引擎自己的 DMA 搬运，不使用中断。
// 寄存器和取值来自 Linux 的 geni-se.h、qcom_geni_serial.c、gcc-sm8250.c 和 pinctrl-sm8250.c
#pragma once
#include <IOKit/IOBufferMemoryDescriptor.h>
#include "../Common/Registers.h"

class SerialPort {
  Registers engine, clocks;
  IOBufferMemoryDescriptor *buffer = nullptr;
  uint8_t *bytes = nullptr;
  uint64_t physical = 0;
  unsigned samples = 16;                       // 每一位采样几次，和引擎的版本有关
  unsigned inFlight = 0;                       // 正在发送的字节数
  bool sent = false;                           // 上一次发送成功
  bool stuck = false;                          // 有一个包没有发完
  bool deaf = false;                           // 有一批没有收好，或者接收停不下来
  bool listening = false;                      // 接收的缓冲区交给了 DMA，还没有确认它停下
  uint64_t deadline = 0;

  bool setClock(uint32_t numerator, uint32_t denominator);
  void waitForBytes();                         // 让 DMA 准备接收下一批
  bool waitFor(unsigned offset, uint32_t bit);
  bool stop(bool receiving);
  bool stopReceiving();

public:
  static constexpr unsigned batch = 2048;      // 一次收或发最多的字节数

  bool start();
  bool setSpeed(uint32_t baud);                // 115200 或 3200000，同时重新开始接收。接收停不下来时什么也不改，返回 false
  void hold(bool stop);                        // 让对方暂停发送
  bool send(const uint8_t *data, unsigned length);        // 等到发完
  bool begin(const uint8_t *data, unsigned length);       // 只开始发送。上一次要先发完
  bool sending();                                         // 还没有发完。对方一直不收，半秒后放弃，见 failed
  // 有一个包没有发完，或者有一批没有收好。两边都不再知道下一个包从哪里开始，所以只应在重新启动对方时调用 recover，此前不收也不发。
  // recover 返回 false：引擎或者 DMA 停不下来，缓冲区还可能被它读写，不能再用
  bool failed() const { return stuck || deaf; }
  bool recover();
  unsigned receive(uint8_t *data);             // 不等待，返回收到的字节数，data 要有 batch 字节
  void logState(const char *when);
};
