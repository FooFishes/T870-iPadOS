/* SPDX-License-Identifier: MIT */
#include "SensorMessages.h"
#include "DspWords.h"
#include "Qrtr.h"

/* ---- protobuf ---- */

enum { wireNumber = 0, wire64 = 1, wireBytes = 2, wire32 = 5 };
struct writer { uint8_t *out; size_t room, at; };
struct reader { const uint8_t *data; size_t bytes, at; };
struct field { uint32_t number, wire; uint64_t value; const uint8_t *data; size_t bytes; };

static void put(struct writer *w, uint8_t byte) { if (w->at < w->room) w->out[w->at] = byte; w->at++; }
static void number(struct writer *w, uint64_t value) {
  while (value > 0x7f) { put(w, (uint8_t)(value | 0x80)); value >>= 7; }
  put(w, (uint8_t)value);
}
static void tag(struct writer *w, uint32_t field, uint32_t wire) { number(w, field << 3 | wire); }
static void fixed(struct writer *w, uint32_t field, uint64_t value, unsigned bytes) {
  tag(w, field, bytes == 8 ? wire64 : wire32);
  for (unsigned i = 0; i < bytes; i++) put(w, (uint8_t)(value >> 8 * i));
}
static void block(struct writer *w, uint32_t field, const uint8_t *data, size_t bytes) {
  tag(w, field, wireBytes);
  number(w, bytes);
  for (size_t i = 0; i < bytes; i++) put(w, data[i]);
}

static int take(struct reader *r, uint64_t *value) {
  *value = 0;
  for (unsigned shift = 0; shift < 64; shift += 7) {
    if (r->at >= r->bytes) return 0;
    const uint8_t byte = r->data[r->at++];
    *value |= (uint64_t)(byte & 0x7f) << shift;
    if (!(byte & 0x80)) return 1;
  }
  return 0;
}
/* 返回 1 表示取到一项，0 表示结束，-1 表示格式不对 */
static int next(struct reader *r, struct field *f) {
  uint64_t key, length = 0;
  if (r->at == r->bytes) return 0;
  if (!take(r, &key) || key >> 32 || !(key >> 3)) return -1;
  *f = (struct field){(uint32_t)(key >> 3), (uint32_t)(key & 7), 0, 0, 0};
  if (f->wire == wireNumber) return take(r, &f->value) ? 1 : -1;
  if (f->wire == wireBytes) { if (!take(r, &length)) return -1; }
  else if (f->wire == wire64) length = 8;
  else if (f->wire == wire32) length = 4;
  else return -1;
  if (length > r->bytes - r->at) return -1;
  f->data = r->data + r->at;
  f->bytes = (size_t)length;
  r->at += (size_t)length;
  if (f->wire == wire64) f->value = dsp_get64(f->data);
  if (f->wire == wire32) f->value = dsp_get32(f->data);
  return 1;
}
#define EACH(r, f) for (int more = next(&r, &f); more; more = next(&r, &f)) if (more < 0) return 0; else

static void text(char *to, size_t room, const struct field *f) {
  size_t i = 0;
  for (; i + 1 < room && i < f->bytes && f->data[i]; i++) to[i] = f->data[i] < 32 || f->data[i] > 126 ? '?' : (char)f->data[i];
  to[i] = 0;
}
static int identifier(const struct field *f, struct sensor_id *id) {
  struct reader r = {f->data, f->bytes, 0};
  struct field part;
  *id = (struct sensor_id){0, 0};
  EACH(r, part) {
    if (part.number == 1 && part.wire == wire64) id->low = part.value;
    if (part.number == 2 && part.wire == wire64) id->high = part.value;
  }
  return 1;
}

/* ---- 请求 ---- */

size_t sensor_request(uint8_t *out, size_t room, uint32_t transaction, const struct sensor_id *id, uint32_t message, const uint8_t *payload, size_t bytes) {
  enum { firstField = QMI_HEADER + 3, tail = 4 };
  uint8_t small[32], request[512];
  if (room < firstField + 2 + tail || bytes > sizeof request - 16) return 0;
  struct writer w = {out + firstField + 2, room - firstField - 2 - tail, 0}, part = {small, sizeof small, 0};
  fixed(&part, 1, id->low, 8);
  fixed(&part, 2, id->high, 8);
  block(&w, 1, small, part.at);
  fixed(&w, 2, message, 4);
  /* 由应用处理器使用，它睡眠时不为数据唤醒它 */
  part.at = 0;
  tag(&part, 1, wireNumber); number(&part, 1);
  tag(&part, 2, wireNumber); number(&part, 1);
  block(&w, 3, small, part.at);
  struct writer inner = {request, sizeof request, 0};
  if (bytes) block(&inner, 2, payload, bytes);
  block(&w, 4, request, inner.at);
  if (w.at > w.room) return 0;
  const uint32_t length = (uint32_t)w.at, fields = 3 + 2 + length + tail;
  qmi_header(out, QMI_REQUEST, transaction, SENSOR_REQUEST, fields);
  out[QMI_HEADER] = 1;
  dsp_put16(out + QMI_HEADER + 1, 2 + length);
  dsp_put16(out + firstField, length);
  uint8_t *kind = out + firstField + 2 + length;       /* 要求用大报告，一条里可以有多个事件 */
  kind[0] = 0x10; dsp_put16(kind + 1, 1); kind[3] = 1;
  return QMI_HEADER + fields;
}
size_t sensor_find_payload(uint8_t *out, size_t room, const char *type) {
  struct writer w = {out, room, 0};
  size_t length = 0;
  while (type[length]) length++;
  block(&w, 1, (const uint8_t *)type, length);
  tag(&w, 2, wireNumber); number(&w, 1);               /* 以后出现新的也告诉我们 */
  tag(&w, 3, wireNumber); number(&w, 0);               /* 不只要默认的那一个 */
  return w.at <= room ? w.at : 0;
}
size_t sensor_rate_payload(uint8_t *out, size_t room, uint32_t hertz) {
  /* 整数换成 float 的二进制内容，内核里不用浮点运算 */
  uint32_t bits = 0;
  if (hertz && hertz < 1u << 24) {
    unsigned top = 31;
    while (!(hertz >> top)) top--;
    bits = (127 + top) << 23 | ((hertz << (23 - top)) & 0x7fffff);
  }
  struct writer w = {out, room, 0};
  fixed(&w, 1, bits, 4);
  return w.at <= room ? w.at : 0;
}

uint32_t sensor_hertz(uint32_t microseconds) {
  if (!microseconds) return 0;
  const uint32_t hertz = (1000000 + microseconds / 2) / microseconds;
  return hertz < 5 ? 5 : hertz > 200 ? 200 : hertz;
}
uint64_t sensor_nanoseconds(uint64_t ticks) { return ticks / 12 * 625 + ticks % 12 * 625 / 12; }   /* 1000 / 19.2 = 625 / 12 */

uint64_t sensor_time(struct sensor_clock *c, uint64_t now, uint64_t measured) {
  enum { second = 1000000000 };
  const uint64_t delta = now - measured;
  /* 差值变小：找到了更准的。大出一秒以上：内核时间被调过，重新开始 */
  if (!c->known || (int64_t)(delta - c->offset) < 0 || delta - c->offset > second) { c->known = 1; c->offset = delta; }
  return now - (delta - c->offset);
}

/* ---- 报告 ---- */

int sensor_report(const uint8_t *fields, size_t bytes, void (*each)(void *context, const struct sensor_event *e), void *context) {
  const struct qmi_message m = {0, 0, 0, (uint32_t)bytes, fields};
  uint32_t size;
  const uint8_t *data = qmi_field(&m, 2, &size);
  if (!data || size < 2 || dsp_get16(data) > size - 2) return -1;
  struct reader r = {data + 2, dsp_get16(data), 0};
  struct field f;
  struct sensor_event e = {{0, 0}, 0, 0, 0, 0};
  int count = 0, more;
  while ((more = next(&r, &f)) == 1) if (f.number == 1 && f.wire == wireBytes && !identifier(&f, &e.id)) return -1;
  if (more < 0) return -1;
  for (r.at = 0; next(&r, &f) == 1;) {
    if (f.number != 2 || f.wire != wireBytes) continue;
    struct reader inner = {f.data, f.bytes, 0};
    struct field part;
    e.message = 0; e.ticks = 0; e.payload = 0; e.bytes = 0;
    while ((more = next(&inner, &part)) == 1) {
      if (part.number == 1 && part.wire == wire32) e.message = (uint32_t)part.value;
      if (part.number == 2 && part.wire == wire64) e.ticks = part.value;
      if (part.number == 3 && part.wire == wireBytes) { e.payload = part.data; e.bytes = part.bytes; }
    }
    if (more < 0) return -1;
    each(context, &e);
    count++;
  }
  return count;
}

static void countSamples(void *context, const struct sensor_event *e) { ((unsigned *)context)[e->message == SENSOR_SAMPLE]++; }
enum sensor_content sensor_content(const uint8_t *data, size_t bytes) {
  unsigned counts[2] = {0, 0};                         /* 别的、读数 */
  struct qmi_message m;
  if (!qmi_read(data, bytes, &m) || m.kind != QMI_INDICATION || (m.id != SENSOR_REPORT_SMALL && m.id != SENSOR_REPORT_LARGE)) return SENSOR_NO_SAMPLES;
  if (sensor_report(m.fields, m.size, countSamples, counts) < 0) counts[0]++;
  return !counts[1] ? SENSOR_NO_SAMPLES : counts[0] ? SENSOR_MIXED : SENSOR_ONLY_SAMPLES;
}

unsigned sensor_found(const uint8_t *payload, size_t bytes, char *type, size_t room, struct sensor_id *ids) {
  struct reader r = {payload, bytes, 0};
  struct field f;
  unsigned count = 0;
  type[0] = 0;
  EACH(r, f) {
    if (f.number == 1 && f.wire == wireBytes) text(type, room, &f);
    if (f.number == 2 && f.wire == wireBytes && count < SENSOR_FOUND_MOST && identifier(&f, &ids[count])) count++;
  }
  return count;
}
int sensor_sample(const uint8_t *payload, size_t bytes, struct sensor_sample *out) {
  struct reader r = {payload, bytes, 0};
  struct field f;
  out->count = out->status = 0;
  EACH(r, f) {
    /* 数值可以逐个放，也可以连续放在一起 */
    if (f.number == 1 && (f.wire == wire32 || f.wire == wireBytes))
      for (size_t at = 0; at + 4 <= f.bytes && out->count < SENSOR_VALUES; at += 4) out->bits[out->count++] = dsp_get32(f.data + at);
    if (f.number == 2 && f.wire == wireNumber) out->status = (uint32_t)f.value;
  }
  return out->count != 0;
}

/* 属性的值是一串“字符串、小数、整数、真假”，可以嵌套，这里只看第一层 */
static int attribute(uint32_t id, const struct field *value, struct sensor_attributes *out) {
  struct reader r = {value->data, value->bytes, 0};
  struct field item, f;
  EACH(r, item) {
    if (item.number != 1 || item.wire != wireBytes) continue;
    struct reader inner = {item.data, item.bytes, 0};
    EACH(inner, f) {
      if (f.number == 2 && f.wire == wireBytes && id < 3) {
        char *const texts[3] = {out->name, out->vendor, out->type};
        text(texts[id], sizeof out->name, &f);
      }
      if (f.number == 3 && f.wire == wire32 && id == 6 && out->rates < 16) out->rateBits[out->rates++] = (uint32_t)f.value;
      if (f.number == 4 && f.wire == wire64 && id == 16) out->stream = (int)f.value;
      if (f.number == 5 && f.wire == wireNumber && id == 3) out->available = f.value != 0;
    }
  }
  return 1;
}
int sensor_attributes(const uint8_t *payload, size_t bytes, struct sensor_attributes *out) {
  struct reader r = {payload, bytes, 0};
  struct field f, part;
  *out = (struct sensor_attributes){.available = -1, .stream = -1};
  EACH(r, f) {
    if (f.number != 1 || f.wire != wireBytes) continue;
    struct reader inner = {f.data, f.bytes, 0};
    struct field value = {0, 0, 0, 0, 0};
    uint32_t id = 0;
    EACH(inner, part) {
      if (part.number == 1 && part.wire == wireNumber) id = (uint32_t)part.value;
      if (part.number == 2 && part.wire == wireBytes) value = part;
    }
    if (value.data && !attribute(id, &value, out)) return 0;
  }
  return 1;
}
uint32_t sensor_error(const uint8_t *payload, size_t bytes) {
  struct reader r = {payload, bytes, 0};
  struct field f;
  EACH(r, f) if (f.number == 1 && f.wire == wireNumber) return (uint32_t)f.value;
  return 0;
}

int32_t sensor_milli(uint32_t bits) {
  const int negative = bits >> 31, exponent = (int)(bits >> 23 & 0xff) - 150;
  uint64_t value = ((uint64_t)(bits & 0x7fffff) | 0x800000) * 1000;
  if (exponent == -150) return 0;
  if (exponent > 7) value = 0x7fffffff;
  else if (exponent >= 0) value <<= exponent;
  else if (exponent > -40) value = (value + (1ull << (-exponent - 1))) >> -exponent;
  else value = 0;
  if (value > 0x7fffffff) value = 0x7fffffff;
  return negative ? -(int32_t)value : (int32_t)value;
}
