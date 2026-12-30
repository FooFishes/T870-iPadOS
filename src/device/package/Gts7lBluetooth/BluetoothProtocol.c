#include "BluetoothProtocol.h"

enum { VENDOR_COMMANDS = 0x3f, MAKER_BROADCOM = 15, FILE_PATCH = 1, FILE_SETTINGS = 2 };
enum { SETTING_ADDRESS = 2, SETTING_PORT = 17, SETTING_SLEEP = 27 };
enum { DOWNLOAD_NO_EVENT = 1 };                                       // 下载方式的第 0 位：各段不发厂商事件

static uint16_t half(const uint8_t *at) { return (uint16_t)(at[0] | at[1] << 8); }
static uint32_t word(const uint8_t *at) { return half(at) | (uint32_t)half(at + 2) << 16; }
static void copy(uint8_t *to, const uint8_t *from, size_t length) { while (length--) *to++ = *from++; }

uint32_t bt_frame(struct bt_framer *f, uint8_t byte) {
  if (!f->have) {
    if (byte == BT_SLEEP || byte == BT_WAKE || byte == BT_AWAKE) { f->packet[0] = byte; return 1; }
    if (byte < BT_COMMAND || byte > BT_STREAM) { f->lost++; return 0; }
  }
  f->packet[f->have++] = byte;
  static const uint8_t heads[] = {[BT_COMMAND] = 4, [BT_DATA] = 5, [BT_VOICE] = 4, [BT_EVENT] = 3, [BT_STREAM] = 5};
  const uint8_t type = f->packet[0], head = heads[type];
  if (f->have < head) return 0;
  const uint32_t body = type == BT_DATA ? half(f->packet + 3) : type == BT_STREAM ? half(f->packet + 3) & 0x3fff : f->packet[head - 1];
  if (head + body > sizeof(f->packet)) { f->lost += f->have; f->have = 0; return 0; }
  if (f->have < head + body) return 0;
  f->have = 0;
  return head + body;
}

uint32_t bt_command(uint8_t out[BT_COMMAND_BYTES], uint16_t opcode, const void *parameters, uint8_t length) {
  out[0] = BT_COMMAND; out[1] = (uint8_t)opcode; out[2] = (uint8_t)(opcode >> 8); out[3] = length;
  copy(out + 4, (const uint8_t *)parameters, length);
  return 4u + length;
}

bool bt_answers(const uint8_t *event, uint32_t length, uint16_t opcode, uint8_t *status) {
  if (length < 3 || event[0] != BT_EVENT) return false;
  if (event[1] == BT_COMPLETE && length >= 6 && half(event + 4) == opcode) { *status = length > 6 ? event[6] : opcode >> 10 == VENDOR_COMMANDS ? 0 : 0xff; return true; }
  if (event[1] == BT_STATUS && length >= 7 && half(event + 5) == opcode) { *status = event[3]; return true; }
  return false;
}

bool qca_answers(const uint8_t *event, uint32_t length, uint8_t kind, uint8_t *result) {
  if (length < 5 || event[0] != BT_EVENT) return false;
  // 厂商事件：0，回答的类型，内容。两种回答的类型和所问的不是同一个数字
  if (event[1] == BT_VENDOR) {
    if (event[4] != (kind == QCA_TELL_VERSION ? 2 : 4)) return false;
    *result = event[3] ? event[3] : kind == QCA_SEND && length > 5 ? event[5] : 0;
    return true;
  }
  if (!bt_answers(event, length, QCA_PATCH, result)) return false;
  if (*result) return true;
  return length > 7 && event[7] == kind;
}

bool qca_read_version(const uint8_t *event, uint32_t length, struct qca_version *out) {
  uint8_t result;
  if (!qca_answers(event, length, QCA_TELL_VERSION, &result) || result) return false;
  // 放在命令的回答里时，类型后面还有一个字节是内容的长度
  const uint32_t at = event[1] == BT_VENDOR ? 5 : 9;
  if (length < at + 12) return false;
  *out = (struct qca_version){.product = word(event + at), .patch = half(event + at + 4), .rom = half(event + at + 6), .chip = word(event + at + 8)};
  return true;
}
uint8_t qca_file_version(const struct qca_version *v) { return (uint8_t)((v->rom & 0xf00) >> 4 | (v->rom & 0xf)); }

static bool file_valid(const uint8_t *file, size_t length, uint8_t kind) {
  return length > 4 && file[0] == kind && (word(file) >> 8) == length - 4;
}

bool qca_patch_valid(const uint8_t *file, size_t length, bool *silent) {
  if (length < 40 || !file_valid(file, length, FILE_PATCH)) return false;
  *silent = file[14] & DOWNLOAD_NO_EVENT;
  return true;
}

bool qca_settings_prepare(uint8_t *file, size_t length, const uint8_t address[6], uint8_t speed) {
  if (!file_valid(file, length, FILE_SETTINGS)) return false;
  unsigned found = 0;
  for (size_t at = 4; at + 12 <= length;) {
    const uint16_t kind = half(file + at), bytes = half(file + at + 2);
    uint8_t *data = file + at + 12;
    if (at + 12 + bytes > length) return false;
    if (kind == SETTING_ADDRESS && bytes == 6) { for (int i = 0; i < 6; i++) data[i] = address[5 - i]; found |= 1; }
    if (kind == SETTING_PORT && bytes >= 3) { data[0] &= 0x7f; data[1] = speed; found |= 2; }
    if (kind == SETTING_SLEEP && bytes) { data[0] &= 0xfe; found |= 4; }
    at += 12u + bytes;
  }
  return found == 7;
}

uint8_t qca_segment(const uint8_t *file, size_t length, size_t at, uint8_t parameters[QCA_SEGMENT + 2]) {
  if (at >= length) return 0;
  const uint8_t bytes = length - at < QCA_SEGMENT ? (uint8_t)(length - at) : QCA_SEGMENT;
  parameters[0] = QCA_SEND; parameters[1] = bytes;
  copy(parameters + 2, file + at, bytes);
  return bytes;
}

uint32_t bt_answer(const uint8_t *command, uint32_t length, uint8_t event[BT_ANSWER_BYTES]) {
  if (length < 4 || command[0] != BT_COMMAND) return 0;
  const uint16_t opcode = half(command + 1);
  const uint8_t vendor = opcode >> 10 == VENDOR_COMMANDS;
  if (!vendor && opcode != BT_READ_FAULTY && opcode != BT_WRITE_FAULTY && opcode != BT_READ_PERIODIC_LIST) return 0;
  // 状态 1：没有这条命令。两条读取命令成功后还有一个字节的值：0，表示不上报、列表大小为 0
  const uint8_t value = opcode == BT_READ_FAULTY || opcode == BT_READ_PERIODIC_LIST, answer[] = {BT_EVENT, BT_COMPLETE, (uint8_t)(4 + value), 1, command[1], command[2], vendor, 0};
  copy(event, answer, 7u + value);
  return 7u + value;
}

void bt_adapt(uint8_t *command, uint32_t length) {
  if (length >= 6 && command[0] == BT_COMMAND && half(command + 1) == BT_LE_SCAN) command[5] &= 1;
}

void bt_disguise(uint8_t *event, uint32_t length) {
  uint8_t status;
  // 状态、HCI 版本、HCI 修订、LMP 版本、厂商、LMP 修订
  if (length >= 15 && bt_answers(event, length, BT_READ_VERSION, &status) && !status) { event[11] = MAKER_BROADCOM; event[12] = 0; }
  // 状态，然后每条命令一位。上面两条在第 18 字节
  if (length >= 7 + 64 && bt_answers(event, length, BT_READ_COMMANDS, &status) && !status) event[7 + 18] |= 1 << 2 | 1 << 3;
  // 状态，然后每项功能一位：12 扩展广播，13 周期广播，24、25 转交周期广播的同步
  if (length >= 7 + 8 && bt_answers(event, length, BT_READ_LE_FEATURES, &status) && !status) { event[7 + 1] &= ~0x30; event[7 + 3] &= ~0x03; }
}

// ---- 在系统和芯片之间搬运 ----

uint32_t bt_pause(uint64_t quiet, uint32_t links) {
  if (quiet < 200) return 1;
  if (quiet < 2000) return 2;
  if (links) return BT_SLOWEST_LINKED;
  return quiet < 10000 ? 5 : BT_SLOWEST;
}

// 数错也没有害处，只影响询问的快慢。通话的语音另算一个连接，它断开时也有 BT_DISCONNECTED
static void count_links(uint32_t *links, const uint8_t *event, uint32_t length) {
  uint8_t status;
  if (length < 4) return;
  const bool made = ((event[1] == BT_CONNECTED || event[1] == BT_VOICE_CONNECTED) && !event[3]) || (event[1] == BT_LE_EVENT && length > 4 && (event[3] == BT_LE_CONNECTED || event[3] == BT_LE_CONNECTED_MORE) && !event[4]);
  if (made) ++*links;
  if (event[1] == BT_DISCONNECTED && !event[3] && *links) --*links;
  if (bt_answers(event, length, BT_RESET, &status) && !status) *links = 0;
}

static void put(struct bt_relay *r, const uint8_t *packet, uint32_t length) {
  const uint32_t at = (r->first + r->count++) % BT_WAITING;
  r->waiting[at].length = length;
  copy(r->waiting[at].bytes, packet, length);
}

static void empty(struct bt_relay *r) { r->first = r->count = r->links = 0; r->blocked = false; }

void bt_relay_restart(struct bt_relay *r) { empty(r); r->clearing = true; r->asked = false; }

void bt_relay_revive(struct bt_relay *r, bool report) {
  static const uint8_t broken[] = {BT_EVENT, BT_HARDWARE_ERROR, 1, 0};
  empty(r);
  r->owes = r->clearing = r->asked = r->failed = false;
  r->resets = 0;
  if (report) put(r, broken, sizeof(broken));
}

static bool is_reset(const uint8_t *packet, uint32_t length) { return length >= 4 && packet[0] == BT_COMMAND && half(packet + 1) == BT_RESET; }

uint32_t bt_relay_step(struct bt_relay *r, const struct bt_relay_port *port, uint64_t now) {
  uint8_t *packet;
  uint32_t length;
  bool moved = false, sending = port->sending(), blocked = false;
  if (r->owes && !sending) {
    static const uint8_t awake = BT_AWAKE;
    port->send(&awake, 1);
    r->owes = false; moved = sending = true;
  }
  if (r->clearing && !r->asked && !sending) {
    uint8_t reset[BT_COMMAND_BYTES];
    port->send(reset, bt_command(reset, BT_RESET, NULL, 0));
    r->resets++; r->limit = now + BT_RESET_LIMIT;
    r->asked = moved = sending = true;
  }
  if (!r->clearing && !sending && r->count < BT_WAITING && (length = port->from_system(&packet))) {
    uint8_t event[BT_ANSWER_BYTES];
    const uint32_t answer = bt_answer(packet, length, event);
    moved = true;
    if (answer) put(r, event, answer);
    else { bt_adapt(packet, length); r->resets += is_reset(packet, length); port->send(packet, length); }
  }
  if (r->count < BT_WAITING - BT_WAITING_ANSWERS && (length = port->from_chip(&packet))) {
    moved = true;
    uint8_t status;
    if (r->resets && bt_answers(packet, length, BT_RESET, &status) && (status || packet[1] == BT_COMPLETE)) {
      r->resets--;
      r->failed |= r->clearing && status;
    }
    if (packet[0] >= BT_AWAKE) r->owes |= packet[0] == BT_WAKE;
    else if (!r->clearing) {
      if (packet[0] == BT_EVENT) { count_links(&r->links, packet, length); bt_disguise(packet, length); }
      put(r, packet, length);
    }
  }
  if (r->clearing && r->asked && !r->failed) {
    if (!r->resets) r->clearing = false;
    else r->failed = now > r->limit;
  }
  while (r->count && !blocked) {
    if (port->deliver(r->waiting[r->first].bytes, r->waiting[r->first].length)) { r->first = (r->first + 1) % BT_WAITING; r->count--; }
    else blocked = true;
  }
  if (blocked && !r->blocked) { r->blocked_since = now; r->stalls++; }
  if (blocked && now - r->blocked_since > r->longest) r->longest = (uint32_t)(now - r->blocked_since);
  r->blocked = blocked;
  if (moved) { r->moved = now; return 0; }
  if (blocked || sending || r->clearing) return 1;
  return r->connected ? bt_pause(now - r->moved, r->links) : 20;
}
