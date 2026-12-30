// 相机硬件的寄存器数值怎样算，不接触硬件，在 tests/ 里有电脑上的测试。
// 位的含义来自 Linux：i2c-qcom-cci.c、clk-rcg2.c、camss-csid-gen2.c、camss-csiphy-3ph-1-0.c（v6.12）
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// ---- CCI：相机专用的 I2C 控制器。命令按 32 位写进队列 ----
enum { CCI_WORDS = 5 };
// 向寄存器写 1 或 2 个字节；bytes 为 0 时只发送寄存器地址（读之前用）。返回字数
unsigned cci_write(uint8_t slave, uint16_t address, uint16_t value, unsigned bytes, uint32_t words[CCI_WORDS]);
unsigned cci_read(uint8_t slave, unsigned bytes, uint32_t words[CCI_WORDS]);
uint16_t cci_value(uint32_t word, unsigned bytes);          // 读到的第一个字里，最低字节不是数据

// ---- 时钟：half_divider 是分频数的两倍，2 表示不分频 ----
uint32_t source_config(unsigned source, unsigned half_divider);

// ---- 供电档位和总线带宽 ----
// RPMh 的档位表每项 2 字节，从低到高，末尾用 0 补齐。返回第一个不低于 least 的序号，没有时返回 -1
int level_index(const uint8_t *table, uint32_t length, uint32_t least);
// 总线上已经有屏幕的票，相机的加在上面，不能取代它。每一项最多 14 位；第 30 位立刻生效，第 29 位有效
uint32_t bus_vote_add(uint32_t before, uint32_t ours);
uint32_t bus_vote_again(uint32_t before);                   // 恢复成 before

// ---- CSID ----
enum { CSI_RAW10 = 0x2b };
uint32_t csid_receiver(unsigned lanes, unsigned phy);       // 各条数据线按顺序接
uint32_t csid_stream(unsigned data_type);                   // 虚拟通道 0，原样输出，不含开始位

// ---- 缓冲区的轮换。硬件一次记住两个地址，写完一个就自动用下一个 ----
struct frame_queue { int8_t writing, next; };
// 写完一帧。返回写好的缓冲区，next 空出来等待补充
int frame_done(struct frame_queue *q);

// ---- 检查收到的数据 ----
// 开始前缓冲区填满 fill。每行可能连续存放，也可能补齐到 16 字节，看超出连续长度的部分有没有被写过。返回每行的字节数
uint32_t received_row(const uint8_t *data, uint32_t width, uint32_t height, uint8_t fill);
// mean：2×2 里四个位置各自的平均值，10 位。detail：同色的左右两个像素平均差多少，单位是十分之一，画面越清晰、噪点越多就越大
struct raw_summary { uint16_t mean[4], low, high, detail; };
struct raw_summary raw_look(const uint8_t *data, uint32_t width, uint32_t height, uint32_t row);

// 曝光不能超过一帧的行数，也不能是 0
uint32_t exposure_limit(uint32_t lines, uint32_t frame_lines, uint32_t margin);
#ifdef __cplusplus
}
#endif
