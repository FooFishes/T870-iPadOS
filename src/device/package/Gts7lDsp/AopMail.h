// 向 AOP（一直运行的电源管理处理器）发送文字消息，告诉它某个协处理器启动或停止。
// 邮箱的寄存器和握手顺序见 Linux 的 drivers/soc/qcom/qcom_aoss.c。在 tests/ 里有电脑上的测试
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

struct aop_mail {
  void *context;
  uint32_t (*read)(void *context, unsigned offset);
  void (*write)(void *context, unsigned offset, uint32_t value);
  void (*kick)(void *context);            // 敲 AOP 的中断
  void (*rest)(void *context);            // 等 1 毫秒
  uint32_t offset, size;                  // 由 aop_mail_open 填写
};
// 成功返回 0，否则返回停在哪一步
int aop_mail_open(struct aop_mail *m);
int aop_mail_send(struct aop_mail *m, const char *text);

#ifdef __cplusplus
}
#endif
