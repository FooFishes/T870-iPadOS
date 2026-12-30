// 协处理器里除了系统还运行着固定的进程：SLPI 的传感器进程、ADSP 的音频进程。它们比系统晚一点就绪，
// 由 QMI 服务 66 报告状态，每颗处理器各有一个。消息格式见 Linux 的 drivers/soc/qcom/pdr_interface.c 和 qcom_pdr_msg.c。
// 只用 C，在 tests/ 里有电脑上的测试
#pragma once
#include "Qrtr.h"
#ifdef __cplusplus
extern "C" {
#endif

enum { PROCESS_SERVICE = 66, PROCESS_WATCH = 0x20, PROCESS_CHANGED = 0x22, PROCESS_ACKNOWLEDGE = 0x23, PROCESS_NAME = 64, PROCESS_MESSAGE = 96 };
enum { PROCESS_UNKNOWN = 0, PROCESS_DOWN = 0x0fffffff, PROCESS_UP = 0x1fffffff, PROCESS_GOING_DOWN = 0x2fffffff, PROCESS_NOT_STARTED = 0x7fffffff };

// 要求报告一个进程现在的状态和以后的变化。返回消息长度，放不下时返回 0
size_t process_watch(uint8_t *out, size_t room, uint32_t transaction, const char *name);
// 从应答或者变化的通知里取出状态，不是这两种消息时返回 PROCESS_UNKNOWN
uint32_t process_state(const struct qmi_message *m);
// 每条变化的通知都要确认，否则它会一直等。返回消息长度，内容不完整时返回 0
size_t process_acknowledge(uint8_t *out, size_t room, uint32_t transaction, const struct qmi_message *changed);
const char *process_state_name(uint32_t state);

// 反过来，协处理器也向应用处理器查询“某项服务由哪个进程提供”，这是 QMI 服务 64，由我们提供。
// Android 里由 pd-mapper 回答，规则和内容见 Linux 的 drivers/soc/qcom/qcom_pd_mapper.c
enum { LOCATOR_SERVICE = 64, LOCATOR_VERSION = 1, LOCATOR_LIST = 0x21, LOCATOR_FAILURE = 0x24, LOCATOR_MESSAGE = 512 };
struct process_domain { const char *name, *service; uint32_t instance; };   // service 是它特有的服务，可以是 NULL；instance 是服务 66 的编号
// 生成对查询或故障报告的应答。返回消息长度，不是这两种请求或者放不下时返回 0
size_t process_locate(uint8_t *out, size_t room, const struct qmi_message *request, const struct process_domain *domains, unsigned count);
// 把消息里的一段文字复制出来，供日志使用
void process_text(const struct qmi_message *m, uint8_t type, char *out, size_t room);

#ifdef __cplusplus
}
#endif
