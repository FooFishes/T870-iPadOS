// SMP2P：两个处理器之间的状态位。每一方有自己的一块，写自己的，读对方的，改动之后敲一下对方的中断。
// 布局和重启时的应答见 Linux 的 drivers/soc/qcom/smp2p.c。在 tests/ 里有电脑上的测试
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { SMP2P_BYTES = 340, SMP2P_HEADER = 20 };
// 状态块在公共内存里的编号，由写的一方和读的一方决定（0 应用处理器，1 调制解调器，2 音频，3 传感器，5 计算）。不认识的返回 0。
// 设备树的 qcom,smem 先列对方写的，再列我们写的（Linux 的 SMP2P_INBOUND 是 0）；传感器处理器固件里的表也是这样
uint32_t smp2p_item(unsigned from, unsigned to);
// 协处理器的 slave-kernel 里的各位
enum { SMP2P_FATAL = 1, SMP2P_READY = 2, SMP2P_HANDOVER = 4, SMP2P_STOPPED = 8 };
// 我们的 sleepstate 里的一位：应用处理器醒着。为 0 时传感器处理器会留着数据不发（高通内核的 smp2p_sleepstate.c）
enum { SMP2P_AWAKE = 1 << 12 };

void smp2p_prepare(volatile uint32_t *out, unsigned local, unsigned remote);
int smp2p_add(volatile uint32_t *out, const char *name);          // 返回编号
void smp2p_publish(volatile uint32_t *out);                       // 最后写标记，对方从这时起可以读
void smp2p_set(volatile uint32_t *out, int entry, uint32_t value);
// 内容至少要有 SMP2P_HEADER 字节，后面的长度由写的一方在里面说明
int smp2p_read(const volatile uint32_t *in, const char *name, uint32_t *value);
// 第 index 个状态的名字（17 字节）和数值，供日志使用。没有时返回 0
int smp2p_entry(const volatile uint32_t *in, unsigned index, char *name, uint32_t *value);
// 对方重启后要应答一次。返回 1 表示写了应答，之后要敲对方的中断
int smp2p_answer_restart(volatile uint32_t *out, const volatile uint32_t *in);

#ifdef __cplusplus
}
#endif
