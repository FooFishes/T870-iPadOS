// SMP2P：两个处理器之间的状态位。每一方有自己的一块，写自己的，读对方的，改动之后敲一下对方的中断。
// 布局和重启时的应答见 Linux 的 drivers/soc/qcom/smp2p.c。在 tests/ 里有电脑上的测试
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { SMP2P_BYTES = 340 };
// 协处理器的 slave-kernel 里的各位
enum { SMP2P_FATAL = 1, SMP2P_READY = 2, SMP2P_HANDOVER = 4, SMP2P_STOPPED = 8 };
// 我们的 sleepstate 里的一位：应用处理器醒着。为 0 时传感器处理器会留着数据不发（高通内核的 smp2p_sleepstate.c）
enum { SMP2P_AWAKE = 1 << 12 };

void smp2p_prepare(volatile uint32_t *out, unsigned local, unsigned remote);
int smp2p_add(volatile uint32_t *out, const char *name);          // 返回编号
void smp2p_publish(volatile uint32_t *out);                       // 最后写标记，对方从这时起可以读
void smp2p_set(volatile uint32_t *out, int entry, uint32_t value);
int smp2p_read(const volatile uint32_t *in, const char *name, uint32_t *value);
// 对方重启后要应答一次。返回 1 表示写了应答，之后要敲对方的中断
int smp2p_answer_restart(volatile uint32_t *out, const volatile uint32_t *in);

#ifdef __cplusplus
}
#endif
