// 0 号 PCIe 控制器另一端的设备，供 Wi-Fi 驱动使用
#pragma once
#include <stdint.h>

namespace pcie {
bool connect();                                                  // 走完全部步骤，失败时隔几秒再试，最多约 15 秒后返回。可以重复调用，也可以来自不同线程
bool powered();                                                  // connect 返回以后：芯片的供电是否已经打开。链路没有建立时也可能是 true
volatile uint8_t *window(uint32_t *size);                        // 设备的寄存器
uint32_t read(unsigned offset, unsigned size);                   // 配置空间
void write(unsigned offset, unsigned size, uint32_t value);
unsigned capability(uint8_t identity);                           // 某个能力在配置空间里的位置，没有时为 0
void openStreams();                                              // 设备发起的访问带上 SMMU 能辨认的编号
void openMessages(uint32_t address);                             // 设备往这个地址写数，控制器收下并记住编号，不会真的写进内存
uint32_t takeMessages();                                         // 收到的编号，每个编号一位
void logErrors();
}  // namespace pcie
