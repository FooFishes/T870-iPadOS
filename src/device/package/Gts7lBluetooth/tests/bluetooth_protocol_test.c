// 在电脑上运行：run.sh [固件目录]
#include "../BluetoothProtocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("第 %d 行：%s\n", __LINE__, #x); } } while (0)

static void framing(void) {
  static struct bt_framer f;
  const uint8_t stream[] = {4, 0x0e, 4, 1, 3, 0x0c, 0, 0xfd, 0x77, 2, 1, 0x20, 3, 0, 9, 8, 7, 4, 0x13, 0, 1, 3, 0x0c, 0};
  const uint32_t lengths[] = {7, 1, 8, 3, 4};
  unsigned at = 0;
  for (unsigned i = 0; i < sizeof(stream); i++) {
    uint32_t n = bt_frame(&f, stream[i]);
    if (n) { CHECK(at < 5 && n == lengths[at]); at++; if (at == 3) CHECK(!memcmp(f.packet, stream + 9, 8)); }
  }
  CHECK(at == 5 && f.lost == 1 && f.have == 0);
  const uint8_t huge[] = {2, 0, 0, 0xff, 0xff};
  for (unsigned i = 0; i < 5; i++) CHECK(!bt_frame(&f, huge[i]));
  CHECK(f.have == 0 && f.lost == 6);
  srand(1);
  for (unsigned i = 0; i < 2000000; i++) { uint32_t n = bt_frame(&f, (uint8_t)rand()); if (n > sizeof(f.packet) || f.have >= sizeof(f.packet)) { CHECK(0); break; } }
  checks++;
}

static void answers(void) {
  uint8_t out[BT_COMMAND_BYTES], event[BT_ANSWER_BYTES], status = 9;
  CHECK(bt_command(out, BT_RESET, NULL, 0) == 4 && !memcmp(out, "\1\3\x0c\0", 4) && bt_answer(out, 4, event) == 0);
  CHECK(bt_command(out, 0xfc18, "abcdef", 6) == 10 && bt_answer(out, 10, event) == 7);
  CHECK(bt_answers(event, 7, 0xfc18, &status) && status == 1 && !bt_answers(event, 7, 0xfc19, &status));
  CHECK(!bt_answer(out, 3, event));
  uint8_t version[] = {4, 0x0e, 12, 1, 1, 0x10, 0, 11, 1, 2, 11, 0x1d, 0, 4, 3};
  bt_disguise(version, 14); CHECK(version[11] == 0x1d);
  bt_disguise(version, 15); CHECK(version[11] == 15 && version[12] == 0 && version[13] == 4 && version[10] == 11);
  CHECK(bt_command(out, 0x0c5b, "\1", 1) == 5 && bt_answer(out, 5, event) == 7 && bt_answers(event, 7, 0x0c5b, &status) && !status);
  CHECK(bt_command(out, 0x0c5a, NULL, 0) == 4 && bt_answer(out, 4, event) == 8 && event[2] == 5 && bt_answers(event, 8, 0x0c5a, &status) && !status && !event[7]);
  CHECK(bt_command(out, 0x204a, NULL, 0) == 4 && bt_answer(out, 4, event) == 8 && bt_answers(event, 8, 0x204a, &status) && !status && !event[7]);
  CHECK(bt_command(out, 0x200c, "\1\x1d", 2) == 6 && !bt_answer(out, 6, event));
  bt_adapt(out, 6); CHECK(!memcmp(out, "\1\x0c\x20\2\1\1", 6));
  CHECK(bt_command(out, 0x200b, "\1\x1d", 2) == 6); bt_adapt(out, 6); CHECK(out[5] == 0x1d);
  uint8_t features[15] = {4, 0x0e, 12, 1, 3, 0x20, 0, 0xff, 0xfd, 0x81, 0x0f};
  bt_disguise(features, 14); CHECK(features[8] == 0xfd);
  bt_disguise(features, 15); CHECK(features[7] == 0xff && features[8] == 0xcd && features[9] == 0x81 && features[10] == 0x0c);
  uint8_t commands[71] = {4, 0x0e, 68, 1, 2, 0x10, 0};
  commands[25] = 0x83; bt_disguise(commands, 70); CHECK(commands[25] == 0x83);
  bt_disguise(commands, 71); CHECK(commands[25] == 0x8f && !commands[24] && !commands[26]);
  const uint8_t vendor[] = {4, 0xff, 14, 0, 2, 0x10, 0, 0, 0, 0xef, 0x5d, 0, 2, 0x1, 0x02, 0x0a, 0x40};
  struct qca_version v;
  CHECK(qca_read_version(vendor, 17, &v) && v.product == 16 && v.patch == 0x5def && v.rom == 0x200 && v.chip == 0x400a0201 && qca_file_version(&v) == 0x20);
  CHECK(!qca_read_version(vendor, 16, &v));
  const uint8_t complete[] = {4, 0x0e, 18, 1, 0, 0xfc, 0, 0x19, 12, 0x10, 0, 0, 0, 0xef, 0x5d, 0, 2, 0x1, 0x02, 0x0a, 0x40};
  v = (struct qca_version){0};
  CHECK(qca_read_version(complete, 21, &v) && v.product == 16 && v.patch == 0x5def && v.rom == 0x200 && v.chip == 0x400a0201 && !qca_read_version(complete, 20, &v));
  CHECK(!qca_answers(complete, 21, QCA_SEND, &status));
  const uint8_t segment[] = {4, 0x0e, 5, 1, 0, 0xfc, 0, 0x1e}, old[] = {4, 0xff, 3, 0, 4, 1};
  CHECK(qca_answers(segment, 8, QCA_SEND, &status) && !status && qca_answers(old, 6, QCA_SEND, &status) && status == 1);
  const uint8_t failed[] = {4, 0x0f, 4, 1, 1, 0, 0xfc};
  CHECK(bt_answers(failed, 7, QCA_PATCH, &status) && status == 1);
}

// ---- 搬运：芯片、系统和串口都是假的，时间按毫秒前进 ----
static uint64_t now, arrives, seen;                                   // 芯片的包在 arrives 到达，seen 是交给系统的时间
static unsigned fromSystem, fromChip, waitingCommands, waitingEvents; // 已经取走的；还没有取走的
static unsigned sent, sentAwake, delivered, sendTakes;
static uint64_t sendDone;
static bool slow, local, wakes;                                       // 系统不读；系统的命令由 bt_answer 回答；芯片发来的是 BT_WAKE
static uint8_t last;
static uint32_t system_packet(uint8_t **packet) {
  static uint8_t command[BT_COMMAND_BYTES];
  if (!waitingCommands) return 0;
  waitingCommands--; fromSystem++;
  *packet = command;
  return bt_command(command, local ? 0xfc18 : BT_READ_VERSION, NULL, 0);
}
static uint32_t chip_packet(uint8_t **packet) {
  static uint8_t event[5];
  if (!waitingEvents || now < arrives) return 0;
  waitingEvents--; fromChip++;
  memcpy(event, "\4\x13\2", 3); event[3] = (uint8_t)fromChip; event[4] = 0;
  if (wakes) event[0] = BT_WAKE;
  *packet = event;
  return wakes ? 1 : 5;
}
static bool sending(void) { return now < sendDone; }
static void send_packet(const uint8_t *packet, uint32_t length) {
  CHECK(!sending() && length);
  if (packet[0] == BT_AWAKE) sentAwake++; else sent++;
  sendDone = now + sendTakes;
}
static bool give(const uint8_t *packet, uint32_t length) {
  if (slow) return false;
  if (length == 5) { CHECK(packet[3] == (uint8_t)(last + 1)); last = packet[3]; seen = now; }        // 顺序不变，也没有丢
  delivered++;
  return true;
}
static const struct bt_relay_port port = {system_packet, chip_packet, sending, send_packet, give};
static struct bt_relay relay;
static unsigned rounds;
static void fresh(void) {
  memset(&relay, 0, sizeof(relay)); relay.connected = true;
  now = 1000000; arrives = seen = sendDone = 0; relay.moved = now;
  fromSystem = fromChip = waitingCommands = waitingEvents = sent = sentAwake = delivered = sendTakes = rounds = last = 0;
  slow = local = wakes = false;
}
static void run_until(uint64_t end) {
  while (now < end) { const uint32_t wait = bt_relay_step(&relay, &port, now); rounds++; CHECK(wait <= 20); now += wait; }
}

static void idle(void) {
  // 安静一分钟：询问的次数明显少于每毫秒一次
  fresh(); run_until(now + 60000);
  printf("安静一分钟：没有设备询问 %u 次", rounds); CHECK(rounds < 8000);
  fresh(); relay.links = 1; run_until(now + 60000);
  printf("，连着设备 %u 次\n", rounds); CHECK(rounds < 16000);
  fresh(); relay.connected = false; run_until(now + 60000); CHECK(rounds <= 3001);
  // 安静多久以后来一个包，最多晚多少毫秒
  static const struct { unsigned quiet, links, most; } cases[] = {{100, 1, 1}, {1000, 1, 2}, {5000, 1, 4}, {60000, 1, 4}, {5000, 0, 5}, {60000, 0, 10}};
  for (unsigned c = 0; c < sizeof(cases) / sizeof(*cases); c++)
    for (unsigned phase = 0; phase < 40; phase++) {
      fresh(); relay.links = cases[c].links; arrives = now + cases[c].quiet + phase; waitingEvents = 1;
      run_until(arrives + 30);
      CHECK(delivered == 1 && seen - arrives <= cases[c].most);
    }
  for (uint64_t q = 0; q < 20000; q++) CHECK(bt_pause(q, 0) >= 1 && bt_pause(q, 0) <= BT_SLOWEST && bt_pause(q, 1) <= BT_SLOWEST_LINKED && bt_pause(q + 1, 0) >= bt_pause(q, 0));
}

static void stalls(void) {
  // 系统 8 秒不读：芯片的包一个不丢，发给芯片的命令照常发出
  fresh(); slow = true; waitingEvents = 100;
  run_until(now + 1000);
  CHECK(fromChip == BT_WAITING - BT_WAITING_ANSWERS && relay.blocked);
  waitingCommands = 50; run_until(now + 1000);
  CHECK(sent == 50 && fromSystem == 50);
  local = true; waitingCommands = 5; run_until(now + 6000);             // 由这里回答的命令，也要等有位置
  CHECK(fromSystem == 50 + BT_WAITING_ANSWERS && !delivered);
  slow = false; run_until(now + 100);
  CHECK(fromChip == 100 && fromSystem == 55 && delivered == 105 && last == 100 && !relay.blocked && relay.stalls == 1 && relay.longest >= 7990 && relay.longest <= 8010);
  // 串口发一个包要 400 毫秒（芯片让我们等待）：期间芯片的包照常交给系统
  fresh(); sendTakes = 400; waitingCommands = 2; waitingEvents = 20; run_until(now + 300);
  CHECK(sent == 1 && delivered == 20);
  run_until(now + 300); CHECK(sent == 2);
  // 芯片要求回答时串口正忙：等空出来再回答，而且先于其他的包
  fresh(); sendTakes = 10; waitingCommands = 2; run_until(now + 5);
  wakes = true; waitingEvents = 1; run_until(now + 6);
  CHECK(sent == 1 && sentAwake == 1 && !delivered);
  run_until(now + 20); CHECK(sent == 2 && sentAwake == 1);
}

// 两个连接之间用一条复位命令划清：它的回答之前，芯片的包都不交出去，系统的命令也不发
static uint8_t *event;
static unsigned resets;
static bool speak;                                                     // 芯片回答复位
static uint8_t good[] = {4, 0x0e, 4, 1, 3, 0x0c, 0}, *reset = good;
static uint32_t reset_length = sizeof(good);
static uint32_t old_or_reset(uint8_t **packet) {
  if (waitingEvents) return chip_packet(packet);
  if (!resets || !speak) return 0;
  resets--; *packet = reset;
  return reset_length;
}
static void count_resets(const uint8_t *packet, uint32_t length) { resets += length == 4 && packet[1] == 3 && packet[2] == 0x0c; send_packet(packet, length); }
static void between(void) {
  static const struct bt_relay_port both = {system_packet, old_or_reset, sending, count_resets, give};
#define STEPS(until) for (const uint64_t end = (until); now < end;) { const uint32_t wait = bt_relay_step(&relay, &both, now); CHECK(wait <= 20); now += wait ? wait : 1; }
  for (unsigned busy = 0; busy < 2; busy++) {
    fresh(); resets = 0; speak = false; sendTakes = busy ? 100 : 0;
    slow = true; waitingEvents = 3; STEPS(now + 10); CHECK(relay.count == 3);
    if (busy) { waitingCommands = 1; STEPS(now + 5); CHECK(sent == 1 && sending()); }    // 正在发送前一个连接的命令，先等它发完
    bt_relay_restart(&relay); slow = false; CHECK(!relay.count);
    waitingEvents = 20; waitingCommands = 1; STEPS(now + 90 + busy * 100);
    CHECK(sent == 1 + busy && resets == 1 && !delivered && !waitingEvents && waitingCommands == 1 && !relay.failed);
    speak = true; STEPS(now + 200);
    CHECK(!relay.clearing && !delivered && sent == 2 + busy && !waitingCommands);
    last = 23; waitingEvents = 1; STEPS(now + 50); CHECK(delivered == 1 && last == 24);
  }
  // 前一个连接自己的复位还没有回答：要等到两次都回答
  fresh(); resets = 0; speak = false; relay.resets = resets = 1;
  bt_relay_restart(&relay); STEPS(now + 10); CHECK(resets == 2 && relay.clearing);
  speak = true; bt_relay_step(&relay, &both, now); CHECK(relay.clearing); bt_relay_step(&relay, &both, now); CHECK(!relay.clearing && !delivered);
  // 一直不回答
  fresh(); resets = 0; speak = false; bt_relay_restart(&relay);
  STEPS(now + BT_RESET_LIMIT - 5); CHECK(!relay.failed); STEPS(now + 20); CHECK(relay.failed && relay.clearing && !delivered);
  relay.owes = true; bt_relay_revive(&relay, true);
  CHECK(!relay.failed && !relay.clearing && !relay.resets && !relay.owes && relay.count == 1 && !memcmp(relay.waiting[0].bytes, "\4\x10\1\0", 4));
  STEPS(now + 10); CHECK(delivered == 1 && !relay.count);
  bt_relay_revive(&relay, false); CHECK(!relay.count);
  // 回答了，但没有复位成功：新的连接的命令不能发出去。最后一种是“已经开始”，还要等真正的结果
  static uint8_t bad[][7] = {{4, 0x0e, 4, 1, 3, 0x0c, 0x0c}, {4, 0x0f, 4, 0x0c, 1, 3, 0x0c}, {4, 0x0e, 3, 1, 3, 0x0c}, {4, 0x0f, 4, 0, 1, 3, 0x0c}};
  for (unsigned i = 0; i < 4; i++) {
    fresh(); resets = 0; speak = true; waitingCommands = 1; reset = bad[i]; reset_length = 3u + bad[i][2];
    bt_relay_restart(&relay); STEPS(now + 100);
    CHECK(relay.failed == (i < 3) && relay.clearing && sent == 1 && waitingCommands == 1 && !delivered);
    STEPS(now + BT_RESET_LIMIT); CHECK(relay.failed && sent == 1 && waitingCommands == 1);
    // 没有断开时，复位是系统自己要求的，结果交给它，由它决定
    fresh(); resets = relay.resets = 1; STEPS(now + 100);
    CHECK(!relay.failed && delivered == 1 && relay.resets == (i == 3));
  }
  reset = good; reset_length = sizeof(good);
#undef STEPS
}

static uint32_t one_event(uint8_t **packet) { *packet = event; const uint32_t length = event ? event[2] + 3u : 0; event = NULL; return length; }
static bool take(const uint8_t *packet, uint32_t length) { (void)packet; (void)length; return true; }
static uint32_t links_after(const char *bytes, uint32_t length) {
  static uint8_t copy[32];
  static const struct bt_relay_port one = {system_packet, one_event, sending, send_packet, take};
  memcpy(copy, bytes, length); event = copy;
  bt_relay_step(&relay, &one, now);
  return relay.links;
}
static void links(void) {
  fresh();
  CHECK(links_after("\4\3\x0b\4\1\0\0\0\0\0\0\0\1\0", 14) == 0);       // 没有连上
  CHECK(links_after("\4\3\x0b\0\1\0\0\0\0\0\0\0\1\0", 14) == 1);
  CHECK(links_after("\4\x2c\x04\0\2\0\0", 7) == 2);                           // 通话的语音
  CHECK(links_after("\4\x05\4\0\2\0\x13", 7) == 1);
  CHECK(links_after("\4\x3e\x04\x0a\0\3\0", 7) == 2 && links_after("\4\x3e\x04\1\x3e\3\0", 7) == 2 && links_after("\4\x3e\x04\2\0\3\0", 7) == 2);
  CHECK(links_after("\4\x0e\4\1\3\x0c\0", 7) == 0);                            // 复位以后全部断开
  CHECK(links_after("\4\x05\4\0\2\0\x13", 7) == 0);
}

static uint8_t *load(const char *folder, const char *name, size_t *length) {
  char path[600]; snprintf(path, sizeof(path), "%s/%s", folder, name);
  FILE *file = fopen(path, "rb"); if (!file) return NULL;
  uint8_t *bytes = malloc(1 << 20); *length = fread(bytes, 1, 1 << 20, file); fclose(file);
  return realloc(bytes, *length);
}

static void files(const char *folder) {
  size_t length = 0;
  bool silent = false;
  uint8_t *patch = load(folder, "htbtfw20.tlv", &length);
  if (!patch) { printf("没有固件，跳过\n"); return; }
  CHECK(qca_patch_valid(patch, length, &silent) && silent && !qca_patch_valid(patch, length - 1, &silent));
  uint8_t parameters[QCA_SEGMENT + 2]; size_t at = 0; unsigned segments = 0;
  for (uint8_t n; (n = qca_segment(patch, length, at, parameters)); at += n, segments++) CHECK(parameters[0] == 0x1e && parameters[1] == n && !memcmp(parameters + 2, patch + at, n));
  CHECK(at == length && segments == (length + 242) / 243);
  free(patch);
  uint8_t *settings = load(folder, "htnv20.bin", &length), *before = malloc(length);
  memcpy(before, settings, length);
  CHECK(qca_settings_prepare(settings, length, (const uint8_t *)"\2\0\0\0\0\2", QCA_SPEED_3200000));
  unsigned changed = 0;
  for (size_t i = 0; i < length; i++) changed += settings[i] != before[i];
  printf("设置文件改了 %u 字节\n", changed);
  CHECK(changed <= 9 && !memcmp(settings + 0x5c, "\2\0\0\0\0\2", 6));
  for (size_t cut = 0; cut < length; cut += 7) {                      // 截断的文件不能越界
    uint8_t *part = malloc(cut ? cut : 1); memcpy(part, before, cut);
    if (cut > 4) { part[1] = (uint8_t)(cut - 4); part[2] = (uint8_t)((cut - 4) >> 8); part[3] = 0; }
    qca_settings_prepare(part, cut, (const uint8_t *)"\2\0\0\0\0\2", 17); free(part); checks++;
  }
  free(settings); free(before);
}

int main(int count, char **arguments) {
  framing(); answers(); idle(); stalls(); between(); links(); files(count > 1 ? arguments[1] : ".");
  printf("%u 项检查，%u 项失败\n", checks, failures);
  return failures != 0;
}
