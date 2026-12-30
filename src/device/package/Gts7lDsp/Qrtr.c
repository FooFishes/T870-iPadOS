/* SPDX-License-Identifier: MIT */
#include "Qrtr.h"
#include "DspWords.h"

enum { shortHeader = 16, mostData = 0x4000 };
enum { greetingOwed = 1, greetingSent = 2 };

int qrtr_read(const uint8_t *m, size_t bytes, struct qrtr_packet *p) {
  size_t header;
  if (bytes < shortHeader || bytes & 3) return 0;
  if (m[0] == 1) {
    if (bytes < QRTR_HEADER) return 0;
    header = QRTR_HEADER;
    *p = (struct qrtr_packet){dsp_get32(m + 4), dsp_get32(m + 8), dsp_get32(m + 12), dsp_get32(m + 24), dsp_get32(m + 28), dsp_get32(m + 16) != 0, dsp_get32(m + 20), 0};
  } else if (m[0] == 3) {
    header = shortHeader + (size_t)m[3];
    *p = (struct qrtr_packet){m[1], dsp_get16(m + 8), dsp_get16(m + 10), dsp_get16(m + 12), dsp_get16(m + 14), m[2] & 1, dsp_get32(m + 4), 0};
    if (p->fromPort == (qrtr_control_port & 0xffff)) p->fromPort = qrtr_control_port;
    if (p->toPort == (qrtr_control_port & 0xffff)) p->toPort = qrtr_control_port;
  } else return 0;
  if (p->toPort == 0xffff) p->toPort = qrtr_control_port;
  if (!p->size || p->size > bytes || header + (((size_t)p->size + 3) & ~(size_t)3) != bytes) return 0;
  p->data = m + header;
  return 1;
}

size_t qrtr_write(uint8_t *m, size_t room, const struct qrtr_packet *p) {
  const size_t padded = ((size_t)p->size + 3) & ~(size_t)3;
  if (!p->size || p->size > mostData || QRTR_HEADER + padded > room) return 0;
  const uint32_t words[QRTR_HEADER / 4] = {1, p->type, p->fromNode, p->fromPort, p->confirm, p->size, p->toNode, p->toPort};
  for (unsigned i = 0; i < QRTR_HEADER / 4; i++) dsp_put32(m + 4 * i, words[i]);
  for (size_t i = 0; i < padded; i++) m[QRTR_HEADER + i] = i < p->size ? p->data[i] : 0;
  return QRTR_HEADER + padded;
}

static int control(struct qrtr *q, uint32_t type, const uint32_t *values, unsigned count, uint32_t fromPort, uint32_t toPort) {
  uint8_t body[QRTR_CONTROL] = {0}, message[QRTR_HEADER + QRTR_CONTROL];
  dsp_put32(body, type);
  for (unsigned i = 0; i < count; i++) dsp_put32(body + 4 + 4 * i, values[i]);
  const struct qrtr_packet p = {type, QRTR_LOCAL_NODE, fromPort, q->remote, toPort, 0, QRTR_CONTROL, body};
  return q->send(q->context, message, qrtr_write(message, sizeof message, &p));
}

/* 先问候再说别的。一条发不出去，后面的多半也一样，留到下一次 */
int qrtr_settle(struct qrtr *q) {
  if (!q->greeted) return 0;
  if (q->greeted == greetingOwed) {
    if (!control(q, QRTR_HELLO, NULL, 0, qrtr_control_port, qrtr_control_port)) return 0;
    q->greeted = greetingSent;
  }
  while (q->owed) {
    const struct qrtr_flow f = q->flows[0];
    const uint32_t client[2] = {f.node, f.ours};
    if (!control(q, QRTR_RESUME, client, 2, f.ours, f.theirs)) return 0;
    q->owed--;
    for (uint32_t i = 0; i < q->owed; i++) q->flows[i] = q->flows[i + 1];
  }
  for (uint32_t i = 0; i < q->offered; i++) {
    struct qrtr_offer *o = &q->offers[i];
    const uint32_t values[4] = {o->service, o->instance, QRTR_LOCAL_NODE, o->port};
    if (!o->told && !(o->told = control(q, QRTR_NEW_SERVER, values, 4, qrtr_control_port, qrtr_control_port))) return 0;
  }
  return 1;
}
int qrtr_hello(struct qrtr *q) {
  q->greeted = greetingOwed;
  return qrtr_settle(q);
}
int qrtr_announce(struct qrtr *q, uint32_t service, uint32_t instance, uint32_t port) {
  if (q->offered == QRTR_OFFERS) return 0;
  q->offers[q->offered++] = (struct qrtr_offer){service, instance, port, 0};
  return qrtr_settle(q);
}
/* 确认说的是“到现在为止的都收到了”，所以同一对端口欠几次都只要发一次 */
static void confirm(struct qrtr *q, uint32_t node, uint32_t ours, uint32_t theirs) {
  for (uint32_t i = 0; i < q->owed; i++) if (q->flows[i].node == node && q->flows[i].ours == ours && q->flows[i].theirs == theirs) return;
  if (q->owed == QRTR_FLOWS) { q->lost++; return; }
  q->flows[q->owed++] = (struct qrtr_flow){node, ours, theirs};
}

static void forget(struct qrtr *q, uint32_t i) {
  const struct qrtr_service gone = q->services[i];
  q->services[i] = q->services[--q->count];
  q->changed(q->context, &gone, 0);
}
static void learn(struct qrtr *q, const struct qrtr_service *s, int present) {
  if (!s->service && !s->instance) return;     /* 表示列表结束 */
  for (uint32_t i = 0; i < q->count; i++) {
    const struct qrtr_service *o = &q->services[i];
    if (o->service != s->service || o->instance != s->instance || o->node != s->node) continue;
    if (!present) forget(q, i);
    else if (o->port != s->port) { q->services[i] = *s; q->services[i].serial = ++q->appearances; q->changed(q->context, s, 1); }
    return;
  }
  if (!present) return;
  if (q->count == QRTR_SERVICES) { q->lost++; return; }
  q->services[q->count] = *s;
  q->services[q->count++].serial = ++q->appearances;
  q->changed(q->context, s, 1);
}

void qrtr_handle(struct qrtr *q, const uint8_t *message, size_t bytes) {
  struct qrtr_packet p;
  if (!qrtr_read(message, bytes, &p)) { q->lost++; return; }
  /* 对方每发几条就要一次确认，得不到会停下来 */
  if (p.confirm) confirm(q, p.toNode, p.toPort, p.fromPort);
  qrtr_settle(q);
  if (p.type == QRTR_DATA) { q->receive(q->context, &p); return; }
  if (p.type == QRTR_HELLO) {
    q->remote = p.fromNode;
    if (!q->greeted) qrtr_hello(q);
    return;
  }
  if (p.type == QRTR_BYE) {                    /* 它重新启动以后什么都不记得 */
    while (q->count) forget(q, q->count - 1);
    q->greeted = q->owed = 0;
    for (uint32_t i = 0; i < q->offered; i++) q->offers[i].told = 0;
    return;
  }
  if ((p.type != QRTR_NEW_SERVER && p.type != QRTR_DEL_SERVER) || p.size < QRTR_CONTROL) return;
  const struct qrtr_service s = {dsp_get32(p.data + 4), dsp_get32(p.data + 8), dsp_get32(p.data + 12), dsp_get32(p.data + 16), 0};
  learn(q, &s, p.type == QRTR_NEW_SERVER);
}

const struct qrtr_service *qrtr_find(const struct qrtr *q, uint32_t service) {
  for (uint32_t i = 0; i < q->count; i++) if (q->services[i].service == service) return &q->services[i];
  return NULL;
}
size_t qrtr_data(struct qrtr *q, uint8_t *message, size_t room, uint32_t node, uint32_t port, uint32_t fromPort, const uint8_t *data, size_t bytes) {
  if (bytes > mostData) return 0;
  const struct qrtr_packet p = {QRTR_DATA, QRTR_LOCAL_NODE, fromPort, node, port, (q->sent + 1) % 5 == 0, (uint32_t)bytes, data};
  const size_t length = qrtr_write(message, room, &p);
  if (length) q->sent++;
  return length;
}
int qrtr_send(struct qrtr *q, uint32_t node, uint32_t port, uint32_t fromPort, const uint8_t *data, size_t bytes) {
  uint8_t message[QRTR_HEADER + QRTR_DATA_MOST];
  const size_t length = qrtr_data(q, message, sizeof message, node, port, fromPort, data, bytes);
  if (!length) return 0;
  if (q->send(q->context, message, length)) return 1;
  q->sent--;
  return 0;
}

int qmi_read(const uint8_t *data, size_t bytes, struct qmi_message *m) {
  if (bytes < QMI_HEADER) return 0;
  *m = (struct qmi_message){data[0], dsp_get16(data + 1), dsp_get16(data + 3), dsp_get16(data + 5), data + QMI_HEADER};
  return m->size <= bytes - QMI_HEADER;
}
const uint8_t *qmi_field(const struct qmi_message *m, uint8_t type, uint32_t *size) {
  for (uint32_t at = 0; at + 3 <= m->size;) {
    const uint32_t length = dsp_get16(m->fields + at + 1);
    if (length > m->size - at - 3) return NULL;
    if (m->fields[at] == type) { *size = length; return m->fields + at + 3; }
    at += 3 + length;
  }
  return NULL;
}
void qmi_header(uint8_t *data, uint32_t kind, uint32_t transaction, uint32_t id, uint32_t fields) {
  data[0] = (uint8_t)kind;
  dsp_put16(data + 1, transaction);
  dsp_put16(data + 3, id);
  dsp_put16(data + 5, fields);
}
int qmi_result(const struct qmi_message *m) {
  uint32_t size;
  const uint8_t *value = qmi_field(m, 2, &size);
  if (!value || size < 4) return -1;
  return dsp_get16(value) ? (int)dsp_get16(value + 2) + (dsp_get16(value + 2) == 0) : 0;
}
