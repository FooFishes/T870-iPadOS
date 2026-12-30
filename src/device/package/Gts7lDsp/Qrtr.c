/* SPDX-License-Identifier: MIT */
#include "Qrtr.h"
#include "DspWords.h"

enum { shortHeader = 16, mostData = 0x4000 };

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

static void control(struct qrtr *q, uint32_t type, const uint32_t *values, unsigned count, uint32_t fromPort, uint32_t toPort) {
  uint8_t body[QRTR_CONTROL] = {0}, message[QRTR_HEADER + QRTR_CONTROL];
  dsp_put32(body, type);
  for (unsigned i = 0; i < count; i++) dsp_put32(body + 4 + 4 * i, values[i]);
  const struct qrtr_packet p = {type, QRTR_LOCAL_NODE, fromPort, q->remote, toPort, 0, QRTR_CONTROL, body};
  q->send(q->context, message, qrtr_write(message, sizeof message, &p));
}
void qrtr_hello(struct qrtr *q) {
  q->greeted = 1;
  control(q, QRTR_HELLO, NULL, 0, qrtr_control_port, qrtr_control_port);
}

void qrtr_announce(struct qrtr *q, uint32_t service, uint32_t instance, uint32_t port) {
  const uint32_t values[4] = {service, instance, QRTR_LOCAL_NODE, port};
  control(q, QRTR_NEW_SERVER, values, 4, qrtr_control_port, qrtr_control_port);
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
    else if (o->port != s->port) { q->services[i] = *s; q->changed(q->context, s, 1); }
    return;
  }
  if (!present) return;
  if (q->count == QRTR_SERVICES) { q->lost++; return; }
  q->services[q->count++] = *s;
  q->changed(q->context, s, 1);
}

void qrtr_handle(struct qrtr *q, const uint8_t *message, size_t bytes) {
  struct qrtr_packet p;
  if (!qrtr_read(message, bytes, &p)) { q->lost++; return; }
  /* 对方每发几条就要一次确认，得不到会停下来 */
  if (p.confirm) { const uint32_t client[2] = {p.toNode, p.toPort}; control(q, QRTR_RESUME, client, 2, p.toPort, p.fromPort); }
  if (p.type == QRTR_DATA) { q->receive(q->context, &p); return; }
  if (p.type == QRTR_HELLO) {
    q->remote = p.fromNode;
    if (!q->greeted) qrtr_hello(q);
    return;
  }
  if (p.type == QRTR_BYE) { while (q->count) forget(q, q->count - 1); q->greeted = 0; return; }
  if ((p.type != QRTR_NEW_SERVER && p.type != QRTR_DEL_SERVER) || p.size < QRTR_CONTROL) return;
  const struct qrtr_service s = {dsp_get32(p.data + 4), dsp_get32(p.data + 8), dsp_get32(p.data + 12), dsp_get32(p.data + 16)};
  learn(q, &s, p.type == QRTR_NEW_SERVER);
}

const struct qrtr_service *qrtr_find(const struct qrtr *q, uint32_t service) {
  for (uint32_t i = 0; i < q->count; i++) if (q->services[i].service == service) return &q->services[i];
  return NULL;
}
int qrtr_send(struct qrtr *q, uint32_t node, uint32_t port, uint32_t fromPort, const uint8_t *data, size_t bytes) {
  uint8_t message[QRTR_HEADER + 2048];
  if (bytes > 2048) return 0;
  const struct qrtr_packet p = {QRTR_DATA, QRTR_LOCAL_NODE, fromPort, node, port, ++q->sent % 5 == 0, (uint32_t)bytes, data};
  const size_t length = qrtr_write(message, sizeof message, &p);
  if (length) q->send(q->context, message, length);
  return length != 0;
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
