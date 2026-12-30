/* SPDX-License-Identifier: MIT */
#include "ProcessState.h"
#include "DspWords.h"

static size_t field(uint8_t *out, size_t at, uint8_t type, const void *data, uint32_t size) {
  const uint8_t *from = data;
  out[at] = type;
  dsp_put16(out + at + 1, size);
  for (uint32_t i = 0; i < size; i++) out[at + 3 + i] = from[i];
  return at + 3 + size;
}
size_t process_watch(uint8_t *out, size_t room, uint32_t transaction, const char *name) {
  static const uint8_t yes = 1;
  uint32_t length = 0;
  while (name[length]) length++;
  if (!length || length > PROCESS_NAME || room < QMI_HEADER + 4 + 3 + length) return 0;
  /* 文字不带结尾的 0 */
  const size_t end = field(out, field(out, QMI_HEADER, 1, &yes, 1), 2, name, length);
  qmi_header(out, QMI_REQUEST, transaction, PROCESS_WATCH, (uint32_t)(end - QMI_HEADER));
  return end;
}
uint32_t process_state(const struct qmi_message *m) {
  uint32_t size = 0;
  const uint8_t *value = NULL;
  if (m->kind == QMI_RESPONSE && m->id == PROCESS_WATCH && !qmi_result(m)) value = qmi_field(m, 0x10, &size);
  if (m->kind == QMI_INDICATION && m->id == PROCESS_CHANGED) value = qmi_field(m, 1, &size);
  return value && size == 4 ? dsp_get32(value) : PROCESS_UNKNOWN;
}
size_t process_acknowledge(uint8_t *out, size_t room, uint32_t transaction, const struct qmi_message *changed) {
  uint32_t length = 0, size = 0;
  const uint8_t *name = qmi_field(changed, 2, &length), *number = qmi_field(changed, 3, &size);
  if (changed->id != PROCESS_CHANGED || !name || !length || length > PROCESS_NAME || !number || size != 2 || room < QMI_HEADER + 3 + length + 5) return 0;
  const size_t end = field(out, field(out, QMI_HEADER, 1, name, length), 2, number, 2);
  qmi_header(out, QMI_REQUEST, transaction, PROCESS_ACKNOWLEDGE, (uint32_t)(end - QMI_HEADER));
  return end;
}
const char *process_state_name(uint32_t state) {
  switch (state) {
    case PROCESS_UNKNOWN: return "no answer";
    case PROCESS_DOWN: return "down";
    case PROCESS_UP: return "up";
    case PROCESS_GOING_DOWN: return "going down";
    case PROCESS_NOT_STARTED: return "not started";
    default: return "?";
  }
}

/* ---- 服务由哪个进程提供 ---- */

/* 文字和 name 相同 */
static int equals(const uint8_t *text, uint32_t size, const char *name) {
  uint32_t i = 0;
  while (i < size && name[i] && (uint8_t)name[i] == text[i]) i++;
  return !name[i] && (i == size || !text[i]);
}
size_t process_locate(uint8_t *out, size_t room, const struct qmi_message *request, const struct process_domain *domains, unsigned count) {
  enum { listAt = QMI_HEADER + 7 + 5 + 5 };                                    /* 结果、总数、版本之后 */
  static const uint8_t success[4] = {0}, revision[2] = {1, 0};
  uint32_t size = 0, offset = 0, total = 0, listed = 0;
  if (request->kind != QMI_REQUEST || room < listAt + 4) return 0;
  size_t end = field(out, QMI_HEADER, 2, success, 4);
  if (request->id == LOCATOR_LIST) {
    const uint8_t *service = qmi_field(request, 1, &size), *from;
    uint32_t bytes = 0;
    if (!service) return 0;
    if ((from = qmi_field(request, 0x10, &bytes)) && bytes == 4) offset = dsp_get32(from);
    end = listAt + 4;                                                          /* 后面是逐个的进程 */
    for (unsigned i = 0; i < count; i++) {
      const struct process_domain *d = &domains[i];
      /* 每个进程都有 tms/servreg，它报告进程自己的状态 */
      if (!equals(service, size, "tms/servreg") && !(d->service && equals(service, size, d->service))) continue;
      if (total++ < offset) continue;
      uint32_t length = 0;
      while (d->name[length]) length++;
      if (length > PROCESS_NAME || room - end < 1 + length + 9) return 0;
      out[end++] = (uint8_t)length;
      for (uint32_t k = 0; k < length; k++) out[end++] = (uint8_t)d->name[k];
      dsp_put32(out + end, d->instance);
      out[end + 4] = 0;                                                        /* 没有附加数据 */
      dsp_put32(out + end + 5, 0);
      end += 9;
      listed++;
    }
    uint8_t number[2];
    dsp_put16(number, total);
    field(out, field(out, listAt - 10, 0x10, number, 2), 0x11, revision, 2);
    out[listAt] = 0x12;
    dsp_put16(out + listAt + 1, (uint32_t)(end - listAt - 3));
    out[listAt + 3] = (uint8_t)listed;
  } else if (request->id != LOCATOR_FAILURE) return 0;
  qmi_header(out, QMI_RESPONSE, request->transaction, request->id, (uint32_t)(end - QMI_HEADER));
  return end;
}
void process_text(const struct qmi_message *m, uint8_t type, char *out, size_t room) {
  uint32_t size = 0, i = 0;
  const uint8_t *text = qmi_field(m, type, &size);
  for (; text && i < size && text[i] && i + 1 < room; i++) out[i] = text[i] < 32 || text[i] > 126 ? ' ' : (char)text[i];
  if (room) out[i] = 0;
}
