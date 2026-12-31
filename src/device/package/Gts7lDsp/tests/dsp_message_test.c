// QRTR、QMI 和传感器消息。内容按各自的格式手工写出，逐字节核对
#include "../DspWords.h"
#include "../ProcessState.h"
#include "../Qrtr.h"
#include "../SensorControl.h"
#include "../SensorMessages.h"
#include "check.h"

struct seen { unsigned sent, received, appeared, gone; uint8_t last[4096]; size_t bytes; struct qrtr_packet p; unsigned broken, tried, types[8]; };
// broken：接下来有几条发不出去
static int onSend(void *c, const uint8_t *m, size_t n) {
  struct seen *s = c;
  CHECK(n && n <= sizeof s->last);
  s->tried++;
  if (s->broken) { s->broken--; return 0; }
  s->sent++; s->types[dsp_get32(m + 4) & 7]++; s->bytes = n;
  memcpy(s->last, m, n);
  return 1;
}
static void onReceive(void *c, const struct qrtr_packet *p) { struct seen *s = c; s->received++; s->p = *p; }
static void onChange(void *c, const struct qrtr_service *v, int present) { struct seen *s = c; (void)v; if (present) s->appeared++; else s->gone++; }

static size_t control(uint8_t *m, uint32_t type, uint32_t service, uint32_t instance, uint32_t node, uint32_t port, uint32_t confirm) {
  uint8_t body[QRTR_CONTROL];
  dsp_put32(body, type); dsp_put32(body + 4, service); dsp_put32(body + 8, instance); dsp_put32(body + 12, node); dsp_put32(body + 16, port);
  const struct qrtr_packet p = {type, 9, qrtr_control_port, 1, qrtr_control_port, confirm, sizeof body, body};
  return qrtr_write(m, 256, &p);
}
static void network(void) {
  struct seen s = {0};
  struct qrtr q = {.context = &s, .send = onSend, .receive = onReceive, .changed = onChange, .remote = 0xffffffff};
  uint8_t m[256];
  size_t n = control(m, QRTR_HELLO, 0, 0, 0, 0, 0);
  CHECK(n == 52);
  qrtr_handle(&q, m, n);
  CHECK(q.remote == 9 && s.sent == 1 && s.bytes == 52);
  static const uint8_t hello[52] = {1, 0, 0, 0, 2, 0, 0, 0, 1, 0, 0, 0, 0xfe, 0xff, 0xff, 0xff, 0, 0, 0, 0, 20, 0, 0, 0, 9, 0, 0, 0, 0xfe, 0xff, 0xff, 0xff, 2};
  CHECK(!memcmp(s.last, hello, 52));
  qrtr_handle(&q, m, n);
  CHECK(s.sent == 1);                                        // 不来回问候
  qrtr_handle(&q, m, control(m, QRTR_NEW_SERVER, 400, 1, 9, 77, 0));
  qrtr_handle(&q, m, control(m, QRTR_NEW_SERVER, 400, 1, 9, 77, 0));
  qrtr_handle(&q, m, control(m, QRTR_NEW_SERVER, 66, 1 | 180 << 8, 9, 5, 1));
  CHECK(q.count == 2 && s.appeared == 2 && qrtr_find(&q, 400)->port == 77 && !qrtr_find(&q, 401));
  CHECK(s.sent == 2 && dsp_get32(s.last + 4) == QRTR_RESUME && dsp_get32(s.last + 28) == qrtr_control_port && dsp_get32(s.last + 32) == QRTR_RESUME && dsp_get32(s.last + 36) == 1);
  // 我们提供的服务
  qrtr_announce(&q, 64, 1, 0x4020);
  static const uint8_t announce[52] = {1, 0, 0, 0, 4, 0, 0, 0, 1, 0, 0, 0, 0xfe, 0xff, 0xff, 0xff, 0, 0, 0, 0, 20, 0, 0, 0, 9, 0, 0, 0, 0xfe, 0xff, 0xff, 0xff,
    4, 0, 0, 0, 64, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0x20, 0x40};
  CHECK(s.sent == 3 && s.bytes == 52 && !memcmp(s.last, announce, 52));
  s.sent--;
  // 短的文件头，要求确认
  const uint8_t brief[24] = {3, 1, 1, 0, 5, 0, 0, 0, 9, 0, 77, 0, 1, 0, 0, 0x40, 'a', 'b', 'c', 'd', 'e'};
  qrtr_handle(&q, brief, sizeof brief);
  CHECK(s.received == 1 && s.p.size == 5 && s.p.fromPort == 77 && s.p.toPort == 0x4000 && !memcmp(s.p.data, "abcde", 5));
  CHECK(s.sent == 3 && dsp_get32(s.last + 12) == 0x4000 && dsp_get32(s.last + 24) == 9 && dsp_get32(s.last + 28) == 77 && dsp_get32(s.last + 40) == 0x4000);
  // 发送，每 5 条要一次确认
  unsigned confirms = 0;
  for (int i = 0; i < 10; i++) { CHECK(qrtr_send(&q, 9, 77, 0x4000, (const uint8_t *)"abcde", 5)); confirms += dsp_get32(s.last + 16); }
  CHECK(confirms == 2 && s.bytes == 40 && dsp_get32(s.last + 20) == 5 && !memcmp(s.last + 32, "abcde\0\0\0", 8));
  qrtr_handle(&q, m, control(m, QRTR_DEL_SERVER, 400, 1, 9, 77, 0));
  CHECK(q.count == 1 && s.gone == 1);
  const uint32_t lost = q.lost;
  qrtr_handle(&q, brief, 20);
  qrtr_handle(&q, brief, 3);
  qrtr_handle(&q, hello + 4, 48);
  CHECK(q.lost == lost + 3);
  for (uint32_t i = 0; i < 200; i++) qrtr_handle(&q, m, control(m, QRTR_NEW_SERVER, 1000 + i, 1, 9, i, 0));
  CHECK(q.count == QRTR_SERVICES);
  qrtr_handle(&q, m, control(m, QRTR_BYE, 0, 0, 0, 0, 0));
  CHECK(!q.count && !q.greeted);
}

// 有些消息发不出去：问候、宣布、确认之后都要补上，而且只补一次；数据由调用者决定
static void undelivered(void) {
  struct seen s = {.broken = 1};
  struct qrtr q = {.context = &s, .send = onSend, .receive = onReceive, .changed = onChange, .remote = 9};
  uint8_t m[256];
  CHECK(!qrtr_settle(&q) && !s.tried);                       // 还没有开始
  CHECK(!qrtr_hello(&q) && s.types[QRTR_HELLO] == 0);
  s.broken = 1;
  CHECK(!qrtr_announce(&q, 64, 1, 0x4020) && !s.sent);       // 问候没有发出去之前不说别的
  CHECK(qrtr_settle(&q) && s.types[QRTR_HELLO] == 1 && s.types[QRTR_NEW_SERVER] == 1 && s.sent == 2);
  CHECK(qrtr_settle(&q) && s.sent == 2);
  // 确认：同一对端口只补一次，不同的都要补
  const uint8_t first[24] = {3, 1, 1, 0, 5, 0, 0, 0, 9, 0, 77, 0, 1, 0, 0, 0x40, 'a', 'b', 'c', 'd', 'e'};
  uint8_t second[24];
  memcpy(second, first, sizeof second);
  second[14] = 1;
  s.broken = 3;
  qrtr_handle(&q, first, sizeof first);
  qrtr_handle(&q, first, sizeof first);
  qrtr_handle(&q, second, sizeof second);
  CHECK(s.received == 3 && s.types[QRTR_RESUME] == 0 && q.owed == 2);
  qrtr_handle(&q, m, control(m, QRTR_NEW_SERVER, 400, 1, 9, 77, 0));
  CHECK(s.types[QRTR_RESUME] == 2 && !q.owed && dsp_get32(s.last + 12) == 0x4001 && dsp_get32(s.last + 28) == 77);
  // 数据没有发出去就说没有，而且不影响隔几条要一次确认
  unsigned confirms = 0;
  for (int i = 0; i < 20; i++) {
    s.broken = i % 4 == 0;
    const int lost = (int)s.broken;
    CHECK(qrtr_send(&q, 9, 77, 0x4000, (const uint8_t *)"abcde", 5) == !lost);
    if (!lost) confirms += dsp_get32(s.last + 16);
  }
  CHECK(confirms == 3 && s.types[QRTR_DATA] == 15);
  // 对方说再见又回来：重新问候，再宣布一次；服务换了一个号
  const uint32_t before = qrtr_find(&q, 400)->serial;
  s.broken = 1;
  qrtr_handle(&q, first, sizeof first);
  s.broken = 0;
  qrtr_handle(&q, m, control(m, QRTR_BYE, 0, 0, 0, 0, 0));
  const unsigned resumes = s.types[QRTR_RESUME];
  qrtr_handle(&q, m, control(m, QRTR_HELLO, 0, 0, 0, 0, 0));
  qrtr_handle(&q, m, control(m, QRTR_NEW_SERVER, 400, 1, 9, 77, 0));
  CHECK(s.types[QRTR_HELLO] == 2 && s.types[QRTR_NEW_SERVER] == 2 && s.types[QRTR_RESUME] == resumes && qrtr_find(&q, 400)->serial != before);
  // 服务自己重新启动，端口可能相同；重复的宣布不算
  const uint32_t again = qrtr_find(&q, 400)->serial;
  qrtr_handle(&q, m, control(m, QRTR_NEW_SERVER, 400, 1, 9, 77, 0));
  CHECK(qrtr_find(&q, 400)->serial == again);
  qrtr_handle(&q, m, control(m, QRTR_DEL_SERVER, 400, 1, 9, 77, 0));
  qrtr_handle(&q, m, control(m, QRTR_NEW_SERVER, 400, 1, 9, 77, 0));
  CHECK(qrtr_find(&q, 400)->serial != again);
}

static void qmi(void) {
  const uint8_t good[] = {2, 7, 0, 0x20, 0, 18, 0, 2, 4, 0, 0, 0, 0, 0, 0x10, 8, 0, 1, 2, 3, 4, 5, 6, 7, 8};
  struct qmi_message m;
  uint32_t size;
  CHECK(qmi_read(good, sizeof good, &m) && m.kind == QMI_RESPONSE && m.transaction == 7 && m.id == 0x20 && m.size == 18);
  CHECK(qmi_result(&m) == 0 && qmi_field(&m, 0x10, &size) == good + 17 && size == 8 && !qmi_field(&m, 0x11, &size));
  CHECK(!qmi_read(good, sizeof good - 1, &m));
  uint8_t bad[sizeof good];
  memcpy(bad, good, sizeof good);
  bad[10] = 1; bad[12] = 3;
  CHECK(qmi_read(bad, sizeof bad, &m) && qmi_result(&m) == 3);
  bad[8] = 200;
  CHECK(qmi_read(bad, sizeof bad, &m) && !qmi_field(&m, 0x10, &size) && qmi_result(&m) == -1);
}

static void processes(void) {
  uint8_t out[LOCATOR_MESSAGE];
  struct qmi_message m;
  const uint8_t watch[] = {0, 5, 0, 0x20, 0, 10, 0, 1, 1, 0, 1, 2, 3, 0, 'a', '/', 'b'};
  CHECK(process_watch(out, sizeof out, 5, "a/b") == sizeof watch && !memcmp(out, watch, sizeof watch));
  CHECK(!process_watch(out, sizeof watch - 1, 5, "a/b") && !process_watch(out, sizeof out, 5, ""));
  uint8_t state[] = {2, 5, 0, 0x20, 0, 14, 0, 2, 4, 0, 0, 0, 0, 0, 0x10, 4, 0, 0xff, 0xff, 0xff, 0x1f};
  CHECK(qmi_read(state, sizeof state, &m) && process_state(&m) == PROCESS_UP && !strcmp(process_state_name(process_state(&m)), "up"));
  state[10] = 1; state[12] = 1;
  CHECK(qmi_read(state, sizeof state, &m) && process_state(&m) == PROCESS_UNKNOWN);          // 拒绝时没有状态
  // 变化的通知和确认
  const uint8_t changed[] = {4, 9, 0, 0x22, 0, 18, 0, 1, 4, 0, 0xff, 0xff, 0xff, 0x0f, 2, 3, 0, 'a', '/', 'b', 3, 2, 0, 0x34, 0x12};
  const uint8_t acknowledge[] = {0, 6, 0, 0x23, 0, 11, 0, 1, 3, 0, 'a', '/', 'b', 2, 2, 0, 0x34, 0x12};
  CHECK(qmi_read(changed, sizeof changed, &m) && process_state(&m) == PROCESS_DOWN);
  CHECK(process_acknowledge(out, sizeof out, 6, &m) == sizeof acknowledge && !memcmp(out, acknowledge, sizeof acknowledge));
  CHECK(!process_acknowledge(out, sizeof acknowledge - 1, 6, &m));
  CHECK(qmi_read(state, sizeof state, &m) && !process_acknowledge(out, sizeof out, 6, &m));
  // 查询服务由哪个进程提供
  const struct process_domain domains[] = {{"m/a", "avs/audio", 74}, {"m/r", NULL, 74}};
  const uint8_t ask[] = {0, 7, 0, 0x21, 0, 12, 0, 1, 9, 0, 'a', 'v', 's', '/', 'a', 'u', 'd', 'i', 'o'};
  const uint8_t answer[] = {2, 7, 0, 0x21, 0, 34, 0, 2, 4, 0, 0, 0, 0, 0, 0x10, 2, 0, 1, 0, 0x11, 2, 0, 1, 0, 0x12, 14, 0, 1, 3, 'm', '/', 'a', 74, 0, 0, 0, 0, 0, 0, 0, 0};
  CHECK(qmi_read(ask, sizeof ask, &m) && process_locate(out, sizeof out, &m, domains, 2) == sizeof answer && !memcmp(out, answer, sizeof answer));
  for (size_t room = 0; room < sizeof answer; room++) { uint8_t *small = malloc(room + 1); CHECK(!process_locate(small, room, &m, domains, 2)); free(small); }
  char text[6];
  process_text(&m, 1, text, sizeof text);
  CHECK(!strcmp(text, "avs/a"));
  process_text(&m, 9, text, sizeof text);
  CHECK(!text[0]);
  // 所有进程，从第二个开始
  const uint8_t rest[] = {0, 8, 0, 0x21, 0, 21, 0, 1, 11, 0, 't', 'm', 's', '/', 's', 'e', 'r', 'v', 'r', 'e', 'g', 0x10, 4, 0, 1, 0, 0, 0};
  uint32_t size;
  CHECK(qmi_read(rest, sizeof rest, &m) && process_locate(out, sizeof out, &m, domains, 2) == sizeof answer);
  CHECK(qmi_read(out, sizeof answer, &m) && dsp_get16(qmi_field(&m, 0x10, &size)) == 2 && qmi_field(&m, 0x12, &size)[0] == 1 && size == 14 && qmi_field(&m, 0x12, &size)[4] == 'r');
  // 没有这项服务：列表是空的，仍然成功
  const uint8_t other[] = {0, 7, 0, 0x21, 0, 5, 0, 1, 2, 0, 'a', 'v'};
  CHECK(qmi_read(other, sizeof other, &m) && process_locate(out, sizeof out, &m, domains, 2) == sizeof answer - 13);
  CHECK(qmi_read(out, sizeof answer - 13, &m) && !qmi_result(&m) && !dsp_get16(qmi_field(&m, 0x10, &size)) && qmi_field(&m, 0x12, &size)[0] == 0 && size == 1);
  const uint8_t failure[] = {0, 7, 0, 0x24, 0, 0, 0}, unknown[] = {0, 7, 0, 0x30, 0, 0, 0};
  CHECK(qmi_read(failure, sizeof failure, &m) && process_locate(out, sizeof out, &m, domains, 2) == QMI_HEADER + 7);
  CHECK(qmi_read(unknown, sizeof unknown, &m) && !process_locate(out, sizeof out, &m, domains, 2));
}

struct events { unsigned count; struct sensor_event e[4]; };
static void onEvent(void *c, const struct sensor_event *e) { struct events *s = c; CHECK(s->count < 4); s->e[s->count++] = *e; }

static void requests(void) {
  uint8_t payload[64], out[256];
  size_t n = sensor_find_payload(payload, sizeof payload, "accel");
  const uint8_t find[] = {0x0a, 5, 'a', 'c', 'c', 'e', 'l', 0x10, 1, 0x18, 0};
  CHECK(n == sizeof find && !memcmp(payload, find, n));
  n = sensor_request(out, sizeof out, 3, &sensor_directory, SENSOR_FIND_REQUEST, payload, n);
  const uint8_t whole[] = {
    0, 3, 0, 0x20, 0, 55, 0, 1, 48, 0, 46, 0,
    0x0a, 18, 0x09, 0xab, 0xab, 0xab, 0xab, 0xab, 0xab, 0xab, 0xab, 0x11, 0xab, 0xab, 0xab, 0xab, 0xab, 0xab, 0xab, 0xab,
    0x15, 0, 2, 0, 0, 0x1a, 4, 8, 1, 16, 1, 0x22, 13, 0x12, 11, 0x0a, 5, 'a', 'c', 'c', 'e', 'l', 0x10, 1, 0x18, 0,
    0x10, 1, 0, 1,
  };
  if (n != sizeof whole || memcmp(out, whole, n)) { for (size_t i = 0; i < n; i++) fprintf(stderr, "%02x ", out[i]); fprintf(stderr, "(%zu, not %zu)\n", n, sizeof whole); }
  CHECK(n == sizeof whole && !memcmp(out, whole, n));
  CHECK(!sensor_request(out, 40, 3, &sensor_directory, 1, NULL, 0));
  CHECK(sensor_request(out, sizeof out, 3, &sensor_directory, SENSOR_ATTRIBUTES_REQUEST, NULL, 0) == sizeof whole - 13);
  for (unsigned hertz = 1; hertz < 500; hertz += 7) {
    const float f = (float)hertz;
    CHECK(sensor_rate_payload(payload, sizeof payload, hertz) == 5 && payload[0] == 0x0d && !memcmp(payload + 1, &f, 4));
  }
}
static void rates(void) {
  CHECK(!sensor_hertz(0) && sensor_hertz(50000) == 20 && sensor_hertz(10000) == 100 && sensor_hertz(20000) == 50 && sensor_hertz(16667) == 60);
  CHECK(sensor_hertz(1) == 200 && sensor_hertz(5000) == 200 && sensor_hertz(1000000) == 5 && sensor_hertz(0xffffffff) == 5);
  // 计数器比内核时间大很多，相减会绕过零
  struct sensor_clock c = {0, 0};
  const uint64_t base = 5000000000ull;
  CHECK(sensor_time(&c, 1000, base) == 1000);                    // 第一个样本没有可比的，当作刚刚测量
  CHECK(sensor_time(&c, 3000, base + 1500) == 2500);             // 晚到了 500
  CHECK(sensor_time(&c, 4000, base + 3100) == 4000);             // 到得更快，差值更准
  CHECK(sensor_time(&c, 5000, base + 4000) == 4900 && c.offset == 4000 - (base + 3100));
  CHECK(sensor_time(&c, 5000 + 3000000000ull, base + 4000) == 5000 + 3000000000ull);   // 内核时间跳走
  CHECK(sensor_time(&c, 6000, base + 5000) == 6000);             // 又跳回来
  CHECK(sensor_nanoseconds(19200000) == 1000000000 && sensor_nanoseconds(1) == 52 && sensor_nanoseconds(11) == 572 && sensor_nanoseconds(12) == 625);
  CHECK(sensor_nanoseconds(19200000ull * 86400 * 365 * 100) == 1000000000ull * 86400 * 365 * 100);
}
static void reports(void) {
  // 两个事件：查询结果、一个样本
  uint8_t data[256], *p = data;
  const uint8_t head[] = {0x01, 8, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0x02, 0, 0, 0, 0,
    0x0a, 18, 0x09, 1, 2, 3, 4, 5, 6, 7, 8, 0x11, 9, 10, 11, 12, 13, 14, 15, 16};
  memcpy(p, head, sizeof head); p += sizeof head;
  const uint8_t found[] = {0x12, 45, 0x0d, 0, 3, 0, 0, 0x11, 1, 0, 0, 0, 0, 0, 0, 0, 0x1a, 29,
    0x0a, 7, 's', 'u', 'i', 'd', 'x', 0, 'z', 0x12, 18, 0x09, 5, 0, 0, 0, 0, 0, 0, 0, 0x11, 6, 0, 0, 0, 0, 0, 0, 0};
  memcpy(p, found, sizeof found); p += sizeof found;
  const uint8_t sample[] = {0x12, 32, 0x0d, 1, 4, 0, 0, 0x11, 0, 0, 0, 0, 1, 0, 0, 0, 0x1a, 16, 0x0a, 12, 0, 0, 0x80, 0x3f, 0, 0, 0, 0xc0, 0xc3, 0xf5, 0x1c, 0x41, 0x10, 3};
  memcpy(p, sample, sizeof sample); p += sizeof sample;
  const size_t bytes = (size_t)(p - data);
  dsp_put16(data + 12, (uint32_t)bytes - 14);
  dsp_put16(data + 14, (uint32_t)bytes - 16);
  struct events s = {0};
  CHECK(sensor_report(data, bytes, onEvent, &s) == 2 && s.count == 2);
  CHECK(s.e[0].id.low == 0x0807060504030201ull && s.e[0].id.high == 0x100f0e0d0c0b0a09ull && s.e[0].message == SENSOR_FOUND && s.e[0].ticks == 1);
  char type[16];
  struct sensor_id ids[SENSOR_FOUND_MOST];
  CHECK(sensor_found(s.e[0].payload, s.e[0].bytes, type, sizeof type, ids) == 1 && !strcmp(type, "suidx") && ids[0].low == 5 && ids[0].high == 6);
  struct sensor_sample v;
  CHECK(s.e[1].message == SENSOR_SAMPLE && s.e[1].ticks == 1ull << 32 && sensor_sample(s.e[1].payload, s.e[1].bytes, &v));
  CHECK(v.count == 3 && v.status == 3 && sensor_milli(v.bits[0]) == 1000 && sensor_milli(v.bits[1]) == -2000 && sensor_milli(v.bits[2]) == 9810);
  // 数值逐个放
  const uint8_t loose[] = {0x0d, 0, 0, 0x80, 0x3f, 0x0d, 0, 0, 0, 0x40};
  CHECK(sensor_sample(loose, sizeof loose, &v) && v.count == 2 && sensor_milli(v.bits[1]) == 2000);
  // 截断和乱改的内容不越界（由 AddressSanitizer 检查）
  for (size_t cut = 0; cut < bytes; cut++) {
    uint8_t *copy = malloc(cut + 1);
    memcpy(copy, data, cut);
    if (cut > 16) { dsp_put16(copy + 12, (uint32_t)cut - 14); dsp_put16(copy + 14, (uint32_t)cut - 16); }
    s.count = 0;
    sensor_report(copy, cut, onEvent, &s);
    free(copy);
  }
  srand(1);
  for (int i = 0; i < 20000; i++) {
    uint8_t *copy = malloc(bytes);
    memcpy(copy, data, bytes);
    for (int k = 0; k < 3; k++) copy[14 + (size_t)rand() % (bytes - 14)] = (uint8_t)rand();
    s.count = 0;
    if (sensor_report(copy, bytes, onEvent, &s) > 0)
      for (unsigned k = 0; k < s.count; k++) {
        struct sensor_attributes a;
        sensor_found(s.e[k].payload, s.e[k].bytes, type, sizeof type, ids);
        sensor_sample(s.e[k].payload, s.e[k].bytes, &v);
        sensor_attributes(s.e[k].payload, s.e[k].bytes, &a);
        sensor_error(s.e[k].payload, s.e[k].bytes);
      }
    free(copy);
  }
}
static void attributes(void) {
  const uint8_t data[] = {
    0x0a, 13, 0x08, 0, 0x12, 9, 0x0a, 7, 0x12, 5, 'l', 's', 'm', '6', 0,
    0x0a, 8, 0x08, 3, 0x12, 4, 0x0a, 2, 0x28, 1,
    0x0a, 18, 0x08, 6, 0x12, 14, 0x0a, 5, 0x1d, 0, 0, 0xd0, 0x41, 0x0a, 5, 0x1d, 0, 0, 0x50, 0x42,
    0x0a, 15, 0x08, 16, 0x12, 11, 0x0a, 9, 0x21, 1, 0, 0, 0, 0, 0, 0, 0,
  };
  struct sensor_attributes a;
  CHECK(sensor_attributes(data, sizeof data, &a));
  CHECK(!strcmp(a.name, "lsm6") && !a.vendor[0] && a.available == 1 && a.stream == 1 && a.rates == 2 && sensor_milli(a.rateBits[0]) == 26000 && sensor_milli(a.rateBits[1]) == 52000);
  const uint8_t error[] = {8, 6};
  CHECK(sensor_error(error, 2) == 6 && sensor_error(error, 1) == 0);
}
static void numbers(void) {
  for (int i = -200000; i < 200000; i += 37) {
    const float f = (float)i / 512.0f;
    uint32_t bits;
    memcpy(&bits, &f, 4);
    const double wanted = (double)f * 1000;
    const double off = sensor_milli(bits) - wanted;
    CHECK(off <= 0.5001 && off >= -0.5001);
  }
  CHECK(sensor_milli(0) == 0 && sensor_milli(0x80000000) == 0 && sensor_milli(0x7f800000) == 0x7fffffff && sensor_milli(0xff800000) == -0x7fffffff);
}

// 模拟的传感器和驱动：驱动每秒看一次，同 DspSensors.cpp 的 adjust
enum fault { WORKS, NOT_SENT, REFUSED, NO_REPLY, LIES };     // LIES：接受了但不照做
struct bench { struct sensor_control c; uint32_t rate, requests, transaction, problems[4]; uint64_t now; enum fault fault; int steady; };
static void tick(struct bench *b, uint32_t wanted) {
  enum sensor_problem problem;
  const int due = sensor_control_due(&b->c, wanted, b->steady, b->now, &problem);
  b->problems[problem]++;
  if (due) {
    b->requests++;
    sensor_control_ask(&b->c, wanted, ++b->transaction, b->now);
    if (b->fault == WORKS) b->rate = wanted;
    if (b->fault == NOT_SENT || b->fault == REFUSED) CHECK(sensor_control_result(&b->c, b->transaction, 0, b->now));
    if (b->fault == WORKS || b->fault == LIES) CHECK(sensor_control_result(&b->c, b->transaction, 1, b->now + 5));
  }
  b->now += 1000;
  if (b->rate && b->steady) sensor_control_sample(&b->c, b->now - 5);
}
static void rateControl(void) {
  static const uint32_t steps[][2] = {{0, 50}, {50, 200}, {200, 50}, {50, 0}};
  for (int fault = NOT_SENT; fault <= LIES; fault++)
    for (unsigned k = 0; k < sizeof steps / sizeof *steps; k++) {
      struct bench b = {.now = 100000, .steady = 1};
      const uint32_t from = steps[k][0], to = steps[k][1];
      for (int i = 0; i < 20; i++) tick(&b, from);
      CHECK(b.rate == from && b.requests == (from != 0) && b.problems[SENSOR_FINE] == 20);       // 正常时只请求一次
      const uint32_t before = b.requests;
      b.fault = fault;
      for (int i = 0; i < 120; i++) tick(&b, to);
      // 一直不行：一直再试，但越来越少
      const uint32_t tried = b.requests - before;
      if (fault != LIES || !from || !to) CHECK(tried >= 5 && tried <= 12);
      CHECK(b.rate == from);
      // 好了以后，半分多钟以内恢复，以后不再请求
      b.fault = WORKS;
      for (int i = 0; i < 40; i++) tick(&b, to);
      if (fault != LIES || !from || !to) CHECK(b.rate == to && b.c.hertz == to && !b.c.doubtful);
      const uint32_t settled = b.requests;
      for (int i = 0; i < 100; i++) tick(&b, to);
      CHECK(b.requests == settled);
    }
  // 坏了的时候要求变了：马上请求新的，不等上一次的间隔
  struct bench b = {.now = 100000, .fault = REFUSED, .steady = 1};
  for (int i = 0; i < 60; i++) tick(&b, 50);
  b.fault = WORKS;
  tick(&b, 100);
  CHECK(b.rate == 100 && b.c.hertz == 100 && !b.c.failures);
  // 迟到的回答、别的请求的回答都不算
  enum sensor_problem problem;
  struct sensor_control c = {0};
  sensor_control_ask(&c, 50, 7, 1000);
  sensor_control_ask(&c, 200, 8, 1100);
  CHECK(!sensor_control_result(&c, 7, 1, 1200) && c.waiting && !sensor_control_due(&c, 200, 1, 1300, &problem));
  CHECK(sensor_control_result(&c, 8, 1, 1300) && c.hertz == 200 && !sensor_control_result(&c, 8, 0, 1400) && !c.doubtful);
  // 接受以后又报告出错
  sensor_control_error(&c, 2000);
  CHECK(!sensor_control_due(&c, 200, 1, 2999, &problem) && sensor_control_due(&c, 200, 1, 3000, &problem));
  // 停下以后路上还有几个读数，不算没有停
  c = (struct sensor_control){0};
  sensor_control_ask(&c, 0, 1, 1000);
  sensor_control_result(&c, 1, 1, 1000);
  sensor_control_sample(&c, 1900);
  CHECK(!sensor_control_due(&c, 0, 1, 2000, &problem) && problem == SENSOR_FINE);
  sensor_control_sample(&c, 2100);
  CHECK(!sensor_control_due(&c, 0, 1, 2200, &problem) && problem == SENSOR_STILL_RUNNING && sensor_control_due(&c, 0, 1, 3200, &problem));
  // 有变化才报告的传感器可以一直没有读数；从来没有请求过的不用停
  b = (struct bench){.now = 100000};
  for (int i = 0; i < 100; i++) tick(&b, 0);
  CHECK(!b.requests);
  for (int i = 0; i < 100; i++) tick(&b, 5);
  CHECK(b.requests == 1 && !b.problems[SENSOR_SILENT]);
}

// 查找传感器：前一分钟问 12 次，之后越来越久，一天里最多一百多次，但不会停
static void searching(void) {
  struct sensor_search s = {0};
  int missing, asked = 0, reports = 0;
  uint64_t last = 0, longest = 0;
  for (uint64_t now = 7000; now < 7000 + 86400000; now += 1000) {
    const int due = sensor_search_due(&s, now, &missing);
    CHECK(due || !missing);
    if (missing) { reports++; CHECK(now == 67000); }
    if (!due) continue;
    asked++;
    if (last && now - last > longest) longest = now - last;
    last = now;
    if (now == 62000) CHECK(asked == 12);
  }
  CHECK(reports == 1 && longest == SENSOR_SEARCH_LAST && asked > 140 && asked < 170);
  // 偶尔一次没有发出去：5 秒以后再试，问到了就从头算起
  const uint64_t again = last + SENSOR_SEARCH_LAST;
  CHECK(sensor_search_due(&s, again, &missing) && !missing);
  CHECK(sensor_search_unsent(&s, again) && sensor_search_blocked(&s, again + 4999) && !sensor_search_due(&s, again + 4999, &missing));
  CHECK(!sensor_search_blocked(&s, again + 5000) && sensor_search_due(&s, again + 5000, &missing) && !missing);
  sensor_search_sent(&s, again + 5000);
  CHECK(!sensor_search_due(&s, again + 9999, &missing) && sensor_search_due(&s, again + 10000, &missing));

  // 一小时都发不出去：越来越少试，日志更少，也不说“找了一分钟还没有”，因为根本没有问到
  s = (struct sensor_search){0};
  asked = 0;
  longest = 0;
  int written = 0;
  uint64_t now = 7000;
  for (; now < 7000 + 3600000; now += 1000) {
    if (!sensor_search_due(&s, now, &missing)) { CHECK(!missing); continue; }
    CHECK(!missing);
    if (asked++ && now - last > longest) longest = now - last;
    last = now;
    written += sensor_search_unsent(&s, now);
  }
  CHECK(asked >= 10 && asked <= 14 && written == 4 && longest == SENSOR_SEARCH_LAST);
  // 又能发送了：马上问，再像刚启动时那样每 5 秒一次
  sensor_search_resumed(&s, now);
  CHECK(!sensor_search_blocked(&s, now) && sensor_search_due(&s, now, &missing) && !missing);
  sensor_search_sent(&s, now);
  CHECK(!sensor_search_due(&s, now + 4000, &missing) && sensor_search_due(&s, now + 5000, &missing));
  // 没有失败过的不受影响
  const struct sensor_search same = s;
  sensor_search_resumed(&s, now + 6000);
  sensor_search_sent(&s, now + 6000);
  CHECK(!memcmp(&same, &s, sizeof s));
}

int main(void) { network(); undelivered(); qmi(); processes(); requests(); rates(); rateControl(); searching(); reports(); attributes(); numbers(); PASS("message"); }
