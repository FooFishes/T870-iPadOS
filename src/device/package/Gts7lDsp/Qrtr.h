// QRTR：处理器之间的消息网络，走 GLINK 的 IPCRTR 通道。每个处理器是一个节点，服务登记在端口上，内容是 QMI 消息。
// 格式和名字服务的规则见 Linux 的 net/qrtr。在 tests/ 里有电脑上的测试
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { QRTR_LOCAL_NODE = 1, QRTR_SERVICES = 96, QRTR_HEADER = 32, QRTR_CONTROL = 20, QMI_HEADER = 7,
       QRTR_DATA_MOST = 2048 };                     // 我们一次最多发多少内容
static const uint32_t qrtr_control_port = 0xfffffffe;
enum qrtr_type { QRTR_DATA = 1, QRTR_HELLO = 2, QRTR_BYE = 3, QRTR_NEW_SERVER = 4, QRTR_DEL_SERVER = 5, QRTR_DEL_CLIENT = 6, QRTR_RESUME = 7 };

struct qrtr_packet {
  uint32_t type, fromNode, fromPort, toNode, toPort, confirm, size;
  const uint8_t *data;
};
int qrtr_read(const uint8_t *message, size_t bytes, struct qrtr_packet *p);
size_t qrtr_write(uint8_t *message, size_t room, const struct qrtr_packet *p);   // 返回长度，放不下时返回 0

struct qrtr_service { uint32_t service, instance, node, port, serial; };         // serial 每次出现都不同，用来看出它是不是重新启动过
struct qrtr_offer { uint32_t service, instance, port; int told; };               // 我们提供的服务，told 表示对方已经知道
struct qrtr_flow { uint32_t node, ours, theirs; };
enum { QRTR_OFFERS = 2, QRTR_FLOWS = 8 };
struct qrtr {
  void *context;
  int (*send)(void *context, const uint8_t *message, size_t bytes);             // 返回有没有发出去
  void (*receive)(void *context, const struct qrtr_packet *p);                  // 发给本机某个端口的数据
  void (*changed)(void *context, const struct qrtr_service *s, int present);    // 服务出现或消失
  uint32_t remote, greeted, sent, lost;                                         // greeted：问候已经发出去
  uint32_t offered, owed;
  struct qrtr_offer offers[QRTR_OFFERS];
  struct qrtr_flow flows[QRTR_FLOWS];                                           // 还没有发出去的确认
  uint32_t count, appearances;
  struct qrtr_service services[QRTR_SERVICES];
};
// 问候、宣布服务、确认都不能丢：少一个问候或者确认，对方就不再发数据。没有发出去的都记着，返回是否全部发出去了；
// 之后收到消息时会再试，没有消息来时由调用者隔一会儿调用 qrtr_settle
int qrtr_hello(struct qrtr *q);
int qrtr_announce(struct qrtr *q, uint32_t service, uint32_t instance, uint32_t port);    // 告诉对方我们提供一项服务
int qrtr_settle(struct qrtr *q);
void qrtr_handle(struct qrtr *q, const uint8_t *message, size_t bytes);
const struct qrtr_service *qrtr_find(const struct qrtr *q, uint32_t service);
// 写出一条数据消息，由调用者发送。返回长度，放不下时返回 0
size_t qrtr_data(struct qrtr *q, uint8_t *message, size_t room, uint32_t node, uint32_t port, uint32_t fromPort, const uint8_t *data, size_t bytes);
// 返回有没有发出去，没有时由调用者决定要不要再发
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
