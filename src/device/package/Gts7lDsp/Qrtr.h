// QRTR：处理器之间的消息网络，走 GLINK 的 IPCRTR 通道。每个处理器是一个节点，服务登记在端口上，内容是 QMI 消息。
// 格式和名字服务的规则见 Linux 的 net/qrtr。在 tests/ 里有电脑上的测试
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { QRTR_LOCAL_NODE = 1, QRTR_SERVICES = 96, QRTR_HEADER = 32, QRTR_CONTROL = 20, QMI_HEADER = 7 };
static const uint32_t qrtr_control_port = 0xfffffffe;
enum qrtr_type { QRTR_DATA = 1, QRTR_HELLO = 2, QRTR_BYE = 3, QRTR_NEW_SERVER = 4, QRTR_DEL_SERVER = 5, QRTR_DEL_CLIENT = 6, QRTR_RESUME = 7 };

struct qrtr_packet {
  uint32_t type, fromNode, fromPort, toNode, toPort, confirm, size;
  const uint8_t *data;
};
int qrtr_read(const uint8_t *message, size_t bytes, struct qrtr_packet *p);
size_t qrtr_write(uint8_t *message, size_t room, const struct qrtr_packet *p);   // 返回长度，放不下时返回 0

struct qrtr_service { uint32_t service, instance, node, port; };
struct qrtr {
  void *context;
  void (*send)(void *context, const uint8_t *message, size_t bytes);
  void (*receive)(void *context, const struct qrtr_packet *p);                  // 发给本机某个端口的数据
  void (*changed)(void *context, const struct qrtr_service *s, int present);    // 服务出现或消失
  uint32_t remote, greeted, sent, lost;
  uint32_t count;
  struct qrtr_service services[QRTR_SERVICES];
};
void qrtr_hello(struct qrtr *q);
void qrtr_announce(struct qrtr *q, uint32_t service, uint32_t instance, uint32_t port);   // 告诉对方我们提供一项服务
void qrtr_handle(struct qrtr *q, const uint8_t *message, size_t bytes);
const struct qrtr_service *qrtr_find(const struct qrtr *q, uint32_t service);
int qrtr_send(struct qrtr *q, uint32_t node, uint32_t port, uint32_t fromPort, const uint8_t *data, size_t bytes);

// QMI：一条消息由若干个“编号、长度、内容”组成
enum { QMI_REQUEST = 0, QMI_RESPONSE = 2, QMI_INDICATION = 4 };
struct qmi_message { uint32_t kind, transaction, id, size; const uint8_t *fields; };
int qmi_read(const uint8_t *data, size_t bytes, struct qmi_message *m);
const uint8_t *qmi_field(const struct qmi_message *m, uint8_t type, uint32_t *size);  // 没有时返回 NULL
void qmi_header(uint8_t *data, uint32_t kind, uint32_t transaction, uint32_t id, uint32_t fields);
// 应答里的结果：0 表示成功，其余是 QMI 的错误编号，-1 表示没有这一项
int qmi_result(const struct qmi_message *m);

#ifdef __cplusplus
}
#endif
