// 各项的格式取自 iPadOS 17.7.11 的 IO80211 动态库：它怎样填写请求，怎样读取结果。
// 没有列出的项目一律回答“不支持”，系统按网卡没有这项功能处理
#include "WifiSystem.h"
#include <stdio.h>
#include <string.h>

enum {
  SSID = 1, AUTH_TYPE = 2, CHANNEL = 4, POWERSAVE = 5, TXPOWER = 7, RATE = 8, BSSID = 9, SCAN = 10, SCAN_RESULT = 11, CARD_CAPS = 12, STATE = 13,
  PHY_MODE = 14, OP_MODE = 15, RSSI = 16, NOISE = 17, POWER = 19, ASSOCIATE = 20, ASSOCIATE_RESULT = 21, DISASSOCIATE = 22, SUPPORTED_CHANNELS = 27,
  DRIVER_VERSION = 43, HARDWARE_VERSION = 44, COUNTRY = 51, SCANCACHE_CLEAR = 90, CURRENT_NETWORK = 103, RSSI_BOUNDS = 106, CHANNELS_INFO = 207, HW_SUPPORTED_CHANNELS = 254, ABORT_SCAN = 382,
};
enum { E_IO = 5, E_BUSY = 16, E_INVALID = 22, E_DOWN = 50, E_NOT_CONNECTED = 57, E_UNSUPPORTED = 102 };
enum { FLAG_20MHZ = 2, FLAG_2GHZ = 8, FLAG_5GHZ = 0x10, FLAG_ACTIVE = 0x80 };
enum { AUTH_OPEN = 1, WPA_PSK = 2, WPA2_PSK = 8, STATION = 1, MODES = 0x1be };   // 自动以外的 a、b、g、n、ac、ax
enum { JOIN_PRIVATE_ADDRESS = 1 << 3 };                               // struct join 的 flags
enum { KEY_MASTER = 6, KEY_PASSPHRASE = 10, IE_BYTES = 1024, MOST_CHANNELS = 400 };

struct channel { uint32_t version, number, flags; };
struct network {                                                      // SCAN_RESULT、CURRENT_NETWORK
  uint32_t version;
  struct channel channel;
  uint16_t has_noise;
  int16_t noise, snr, rssi;
  uint16_t beacon, capabilities;
  uint8_t bssid[6], rate_count, unused;
  uint32_t rates[15];
  uint8_t ssid_length, ssid[32], unused2[3];
  uint32_t age;
  uint8_t flags, unused3;
  uint16_t ie_length;
  uint8_t ie[IE_BYTES], source[64];
};
struct scan {
  uint32_t version, network_type;
  uint8_t bssid[6], unused[2];
  uint32_t ssid_length;
  uint8_t ssid[32];
  uint32_t scan_type, phy_mode, dwell, rest, channel_count;
  struct channel channels[MOST_CHANNELS];
  uint64_t flags;
  int32_t signal;
  uint32_t ssid_count;
  struct { uint32_t version, length; uint8_t ssid[32], unused[16]; } ssids[10];
  uint8_t rest_of_request[0x1590 - 0x1548];
};
struct join {
  uint32_t version;
  uint16_t mode, lower, upper, unused;
  uint32_t ssid_length;
  uint8_t ssid[32], bssid[6], unused2[2];
  uint32_t key_version, key_length, key_type, key_index;
  uint8_t key[0xcc - 0x48];
  uint16_t ie_length;
  uint8_t ie[0x1d0 - 0xce];
  uint32_t flags, pmk_length;
  uint8_t pmk[32], unused3[4], address[6];                            // address：系统为这个网络生成并记住的私有地址
  uint8_t rest[0x358 - 0x202];
};
struct channels_info {
  uint32_t version, unused[2];
  uint16_t count;
  uint8_t unused2[0x32e - 0x0e], number[MOST_CHANNELS], indoor[MOST_CHANNELS], radar[MOST_CHANNELS], passive[MOST_CHANNELS], wide40[MOST_CHANNELS], wide80[MOST_CHANNELS];
  uint8_t unused3[0x12d0 - 0xc8e];
  uint32_t bitmap[MOST_CHANNELS];
  uint8_t unused4[MOST_CHANNELS], band6[MOST_CHANNELS], unused5[0x2720 - 0x1c30];
};
#define AT(type, field, offset) _Static_assert(offsetof(struct type, field) == offset, #field)
AT(network, rates, 0x24); AT(network, ssid, 0x61); AT(network, age, 0x84); AT(network, ie_length, 0x8a); AT(network, ie, 0x8c); _Static_assert(sizeof(struct network) == 1228, "");
AT(scan, scan_type, 0x34); AT(scan, channels, 0x48); AT(scan, flags, 0x1308); AT(scan, ssids, 0x1318); _Static_assert(sizeof(struct scan) == 5520, "");
AT(channels_info, count, 0xc); AT(channels_info, number, 0x32e); AT(channels_info, radar, 0x64e); AT(channels_info, wide80, 0xafe); AT(channels_info, bitmap, 0x12d0); AT(channels_info, band6, 0x1aa0);
_Static_assert(sizeof(struct channels_info) == 10016, "");
AT(join, ssid, 0x10); AT(join, bssid, 0x30); AT(join, key, 0x48); AT(join, ie, 0xce); AT(join, flags, 0x1d0); AT(join, pmk, 0x1d8); AT(join, address, 0x1fc); _Static_assert(sizeof(struct join) == 856, "");

// 请求可能来自不同的线程。这些值各自独立，读到旧值也没有害处
static int next_network;                                              // 系统一项一项地取扫描结果，这是下一项
static uint32_t join_result = 1;                                          // 动态库按这个数字查表得到错误，1 是成功

// 以下几项一起改变，改变和报告都要拿着锁（wifi_system_lock）。
// 网卡的消息来自另一个线程，发出以后、送到之前，系统可能已经换了网络或关了 Wi-Fi。没有锁，迟到的“连接成功”会在关闭之后才报告，系统以为还连着
static int powered = 1;                                               // 系统要求的
static enum { JOIN_NONE, JOIN_WAITING, JOIN_DONE } attempt;           // 系统最近一次要求加入网络，进行到哪里。报告失败以后是 NONE：每次只报告一个结果
static int linked;                                                    // 已经告诉系统的
// 连接的序号。系统每次要求加入、离开或开关 Wi-Fi，wanted 加一；网卡开始处理加入请求时把它记在 serving 里。
// 两者不同，说明网卡的消息说的是以前的连接，系统已经不关心了。同一次加入的几个消息序号相同，所以后到的、更确切的原因也认得出。
// timed 是组件检查期限之前的 wanted：期限从系统提出请求时算起，超时的那一次可能还没有开始处理，这时 serving 还是更早的。0 表示没有在检查
static uint32_t wanted_connection, serving_connection, timed_connection;
static int refused;                                                   // 这一次加入已经失败，在等更确切的原因，见 joined
static int off_reported;                                              // 这一次打开失败已经告诉系统
static unsigned off_count;                                            // 连续几次打开失败
static struct { int own; uint8_t bytes[6]; } address = {.own = 1};    // 现在使用的网卡地址，own 表示网卡原来的
static struct nw_bss_info chosen;                                     // 正在使用的接入点，见 CURRENT_NETWORK
static char only[33];                                                 // 见 wifi_system_only

void wifi_system_only(const char *name) {
  size_t length = 0;
  for (; name[length] && length < sizeof(only) - 1; length++) only[length] = name[length];
  only[length] = 0;
}
static int allowed(const uint8_t *ssid, size_t length) { return !only[0] || (length == strlen(only) && !memcmp(ssid, only, length)); }

static int answer(struct wifi_request *request, const void *bytes, size_t length) {
  if (request->length < length || !request->data) return E_INVALID;
  memcpy(request->data, bytes, length);
  request->length = (uint32_t)length;
  return 0;
}
static int value(struct wifi_request *request, uint32_t number) { request->value = number; return 0; }

static struct channel channel_of(uint32_t mhz) {
  struct channel channel = {1, 0, 0};
  if (mhz == 2484) channel.number = 14;
  else if (mhz >= 2412 && mhz <= 2472) channel.number = (mhz - 2407) / 5;
  else if (mhz >= 5000 && mhz < 5950) channel.number = (mhz - 5000) / 5;
  if (channel.number) channel.flags = FLAG_20MHZ | FLAG_ACTIVE | (mhz < 3000 ? FLAG_2GHZ : FLAG_5GHZ);
  return channel;
}

static void describe(const struct nw_bss_info *from, struct network *to) {
  memset(to, 0, sizeof(*to));
  to->version = 1;
  to->channel = channel_of(from->freq_mhz);
  to->rssi = from->signal_dbm;
  to->beacon = from->beacon_int;
  to->capabilities = from->caps;
  memcpy(to->bssid, from->bssid, sizeof(to->bssid));
  to->ssid_length = from->ssid_len <= 32 ? from->ssid_len : 32;
  memcpy(to->ssid, from->ssid, to->ssid_length);
  to->age = from->age_ms;
  // 组件只保留前 384 字节，最后一个元素可能不完整，不能交给系统
  const unsigned length = from->ie_len < sizeof(from->ie) ? from->ie_len : sizeof(from->ie);
  unsigned at = 0;
  while (at + 2 <= length && at + 2 + from->ie[at + 1] <= length) {
    const uint8_t kind = from->ie[at], bytes = from->ie[at + 1];
    for (unsigned i = 0; (kind == 1 || kind == 50) && i < bytes && to->rate_count < 15; i++) to->rates[to->rate_count++] = (from->ie[at + 2 + i] & 0x7f) / 2;
    at += 2 + bytes;
  }
  memcpy(to->ie, from->ie, at);
  to->ie_length = (uint16_t)at;
}

static int connected(struct nw_wifi_status *status) {
  nw_wifi_status_get(status);
  return status->state == NW_STA_UP;
}
// 打开失败时组件自己停在关闭状态，不另外通知
static int radio_on(const struct nw_wifi_status *status) { return powered && status->state != NW_STA_OFF; }

static int channels(struct wifi_request *request) {
  struct { uint32_t version, count; struct channel list[]; } *list = (void *)request->data;
  if (!list || request->length < sizeof(*list) + MOST_CHANNELS * sizeof(struct channel)) return E_INVALID;
  memset(list, 0, request->length);
  list->version = 1;
  struct wifi_channel channel;
  for (int i = 0; i < MOST_CHANNELS && !wifi_system_channel(i, &channel); i++) {
    struct channel entry = channel_of(channel.mhz);
    if (!entry.number) continue;
    if (channel.passive) entry.flags &= ~(uint32_t)FLAG_ACTIVE;
    list->list[list->count++] = entry;
  }
  return 0;
}

static int channels_info(struct wifi_request *request) {
  struct channels_info *info = (struct channels_info *)(void *)request->data;
  if (!info || request->length < sizeof(*info)) return E_INVALID;
  memset(info, 0, request->length);
  info->version = 1;
  struct wifi_channel channel;
  for (int i = 0; i < MOST_CHANNELS && !wifi_system_channel(i, &channel); i++) {
    const struct channel entry = channel_of(channel.mhz);
    if (!entry.number) continue;
    const unsigned at = info->count++;
    info->number[at] = (uint8_t)entry.number;
    info->radar[at] = channel.radar;
    info->passive[at] = channel.passive;
    info->wide40[at] = channel.wide40;
    info->wide80[at] = channel.wide80;
  }
  return 0;
}

int wifi_system_get(struct wifi_request *request) {
  static const char driver[] = "ath11k", hardware[] = "QCA6390";
  struct nw_wifi_status status;
  const int up = connected(&status);
  switch (request->type) {
  case SSID: return up ? answer(request, status.ssid, status.ssid_len <= 32 ? status.ssid_len : 32) : E_NOT_CONNECTED;
  case BSSID: return up ? answer(request, status.bssid, 6) : E_NOT_CONNECTED;
  case CHANNEL: {
    struct { uint32_t version; struct channel channel; } now = {1, channel_of(status.freq_mhz)};
    return up ? answer(request, &now, sizeof(now)) : E_NOT_CONNECTED;
  }
  case RSSI: {
    struct { uint32_t version, radios, unit; int32_t each[4], all, extension[4], extension_all; } signal = {1, 1, 0, {status.signal_dbm}, status.signal_dbm, {0}, 0};
    return up ? answer(request, &signal, sizeof(signal)) : E_NOT_CONNECTED;
  }
  case RATE: return up ? value(request, status.tx_rate_100kbps / 10) : E_NOT_CONNECTED;
  // 最弱、最强和自动加入的门槛。缺少时系统的门槛是 7 dBm，已知的网络永远不会自动加入
  case RSSI_BOUNDS: {
    static const int32_t bounds[4] = {1, -90, -30, -80};
    return answer(request, bounds, sizeof(bounds));
  }
  case STATE: {
    static const uint32_t states[] = {[NW_STA_OFF] = 0, [NW_STA_IDLE] = 0, [NW_STA_SCANNING] = 1, [NW_STA_AUTH] = 2, [NW_STA_ASSOC] = 3, [NW_STA_KEYS] = 3, [NW_STA_UP] = 4};
    const uint32_t now[2] = {1, status.state <= NW_STA_UP ? states[status.state] : 0};
    return answer(request, now, sizeof(now));
  }
  case PHY_MODE: {
    const uint32_t modes[3] = {1, MODES, up ? MODES : 0};
    return answer(request, modes, sizeof(modes));
  }
  case OP_MODE: return value(request, STATION);
  case POWERSAVE: return value(request, 0);
  case CARD_CAPS: {
    // 每一位是一项功能：TKIP（只用于组密钥）1、CCMP 3、短时隙 9、短前导 10、WPA2 14、WMM 17。驱动没有的功能不能声明
    static const uint32_t able[4] = {1 << 1 | 1 << 3 | 1 << 9 | 1 << 10 | 1 << 14 | 1 << 17};
    return answer(request, able, sizeof(able));
  }
  case POWER: {
    const uint32_t power[6] = {1, 1, (uint32_t)radio_on(&status)};
    return answer(request, power, sizeof(power));
  }
  case SCAN_RESULT: {
    struct nw_bss_info found;
    if (request->length < sizeof(struct network) || !request->data) return E_INVALID;
    if (!powered) return E_DOWN;
    do if (nw_wifi_bss_get(next_network, &found)) { next_network = 0; return E_IO; }
    while (next_network++, !allowed(found.ssid, found.ssid_len));
    describe(&found, (struct network *)request->data);
    request->length = sizeof(struct network);
    return 0;
  }
  case CURRENT_NETWORK: {
    struct nw_bss_info found;
    if (request->length < sizeof(struct network) || !request->data) return E_INVALID;
    if (!up) return E_NOT_CONNECTED;
    // 扫描列表是扫描结束时的快照，之后才收到的接入点不在里面，连接时却可能选中它。
    // 系统在连上的瞬间查不到当前网络，会丢弃这次连接，一直显示没有联网
    int i = 0;
    while (!nw_wifi_bss_get(i, &found) && memcmp(found.bssid, status.bssid, 6)) i++;
    if (nw_wifi_bss_get(i, &found)) { wifi_system_lock(); found = chosen; wifi_system_unlock(); }
    if (memcmp(found.bssid, status.bssid, 6)) return E_NOT_CONNECTED;
    describe(&found, (struct network *)request->data);
    request->length = sizeof(struct network);
    return 0;
  }
  case ASSOCIATE_RESULT: return value(request, join_result);
  case SUPPORTED_CHANNELS: case HW_SUPPORTED_CHANNELS: return channels(request);
  case CHANNELS_INFO: return channels_info(request);
  case COUNTRY: {
    uint8_t code[3] = {0};
    return wifi_system_country(code) ? E_UNSUPPORTED : answer(request, code, sizeof(code));
  }
  case DRIVER_VERSION: return answer(request, driver, sizeof(driver));
  case HARDWARE_VERSION: return answer(request, hardware, sizeof(hardware));
  }
  return E_UNSUPPORTED;
}

struct link { uint8_t down, unused[3]; int32_t rssi; int16_t snr, noise; uint32_t unused2; uint8_t unexpected, unused3[3]; uint32_t reason, detail, unused4; };
_Static_assert(sizeof(struct link) == 32, "");

// 告诉系统连接已经断开。只在网卡确实不再使用原来的连接以后调用，要拿着锁
static void lose(int reason) {
  const struct link link = {.down = 1, .unexpected = reason != 0, .reason = (uint32_t)reason};
  if (!linked) return;
  linked = 0;
  wifi_system_link(0);
  wifi_system_event(WIFI_EVENT_SSID, NULL, 0);
  wifi_system_event(WIFI_EVENT_BSSID, NULL, 0);
  wifi_system_event(WIFI_EVENT_LINK, &link, sizeof(link));
}

// 系统有了新的要求，以前的加入请求不再需要结果
static void replace(int joining) { attempt = joining ? JOIN_WAITING : JOIN_NONE; wanted_connection++; refused = 0; }

static int join(const struct join *wanted) {
  if (!wanted->ssid_length || wanted->ssid_length > 32 || !allowed(wanted->ssid, wanted->ssid_length)) return E_INVALID;
  if (!powered) return E_DOWN;
  char password[65];
  size_t length = 0;
  if (wanted->upper & (WPA_PSK | WPA2_PSK)) {
    // 动态库通常已经由密码算出 32 字节的密钥。写成 64 个十六进制数字，驱动就不再计算
    // 放的位置有两种：和密码一起时在 pmk，系统记住的网络只有密钥，在 key，类型是 KEY_MASTER
    const uint8_t *master = wanted->pmk_length == 32 ? wanted->pmk : wanted->key_type == KEY_MASTER && wanted->key_length == 32 ? wanted->key : NULL;
    if (master) {
      for (; length < 64; length++) password[length] = "0123456789abcdef"[master[length / 2] >> (length % 2 ? 0 : 4) & 15];
    } else if (wanted->key_type == KEY_PASSPHRASE && wanted->key_length >= 8 && wanted->key_length <= 63) {
      memcpy(password, wanted->key, length = wanted->key_length);
    } else return E_INVALID;
  } else if (wanted->upper || wanted->lower != AUTH_OPEN || wanted->key_length) return E_UNSUPPORTED;
  // 网卡在加入新网络前才更换地址，所以要在提出请求之前准备好
  const uint8_t *private = wanted->flags & JOIN_PRIVATE_ADDRESS && (wanted->address[0] & 3) == 2 ? wanted->address : NULL;
  wifi_system_address(private);
  const int result = nw_wifi_connect(wanted->ssid, wanted->ssid_length, NULL, length ? password : NULL, length);
  for (volatile char *at = password; at < password + sizeof(password); at++) *at = 0;
  if (result) {                                                       // 没有被接受，原来的连接还在
    wifi_system_address(address.own ? NULL : address.bytes);
    return E_BUSY;
  }
  // 组件接受请求的同时就停用了原来的连接
  lose(0);
  address.own = !private;
  if (private) memcpy(address.bytes, private, sizeof(address.bytes));
  wifi_system_address_changed(private);
  replace(1);
  return 0;
}

void wifi_system_describe_join(const struct wifi_request *request, char *text, size_t size) {
  const struct join *wanted = (const struct join *)request->data;
  if (request->length < sizeof(*wanted)) { snprintf(text, size, "%u bytes", request->length); return; }
  snprintf(text, size, "auth %u/%#x, key type %u with %u bytes, master key %u bytes, flags %#x", wanted->lower, wanted->upper, wanted->key_type, wanted->key_length,
           wanted->pmk_length, wanted->flags);
}

static int set(struct wifi_request *request) {
  switch (request->type) {
  case POWER: {
    struct nw_wifi_status status;
    const uint32_t *power = (const uint32_t *)(const void *)request->data;
    if (!power || request->length < 12) return E_INVALID;
    const int on = power[2] != 0;
    nw_wifi_status_get(&status);
    if (on == powered && on == radio_on(&status)) return 0;           // 上次没有打开成功时，再要求一次就再试一次
    powered = on; next_network = 0; off_reported = 0;
    replace(0);
    nw_wifi_power(on);
    lose(0);
    wifi_system_event(WIFI_EVENT_POWER, NULL, 0);
    return 0;
  }
  case SCAN: {
    const struct scan *scan = (const struct scan *)request->data;
    if (!scan || request->length < sizeof(*scan)) return E_INVALID;
    if (!powered) return E_DOWN;
    const uint8_t *ssid = NULL;
    uint32_t length = 0;
    if (scan->ssid_length && scan->ssid_length <= 32) { ssid = scan->ssid; length = scan->ssid_length; }
    else if (scan->ssid_count == 1 && scan->ssids[0].length && scan->ssids[0].length <= 32) { ssid = scan->ssids[0].ssid; length = scan->ssids[0].length; }
    next_network = 0;
    return nw_wifi_scan(ssid, length) ? E_BUSY : 0;
  }
  case ASSOCIATE: return request->data && request->length >= sizeof(struct join) ? join((const struct join *)request->data) : E_INVALID;
  case DISASSOCIATE: replace(0); nw_wifi_disconnect(); lose(0); return 0;
  case ABORT_SCAN: case SCANCACHE_CLEAR: return 0;                    // 扫描很快会自己结束，结果每次都是新的
  }
  return E_UNSUPPORTED;
}
int wifi_system_set(struct wifi_request *request) {
  wifi_system_lock();
  const int error = set(request);
  wifi_system_unlock();
  return error;
}

void wifi_system_chosen(const struct nw_bss_info *network) { wifi_system_lock(); chosen = *network; wifi_system_unlock(); }

void wifi_system_scanned(void) {
  const uint32_t status = 0;
  next_network = 0;
  wifi_system_event(WIFI_EVENT_SCANNED, &status, sizeof(status));
}

// 告诉系统加入网络的结果，每次请求只有一个
static void finish(int result, const struct nw_wifi_status *status) {
  static const uint8_t meanings[] = {
    [NW_RES_OK] = 1, [NW_RES_NOT_FOUND] = 2, [NW_RES_TIMEOUT] = 9, [NW_RES_REJECTED] = 5, [NW_RES_BAD_KEY] = 21, [NW_RES_UNSUPPORTED] = 3, [NW_RES_FAILED] = 2,
  };
  refused = 0;
  join_result = result >= 0 && result <= NW_RES_FAILED ? meanings[result] : 2;
  if (result == NW_RES_OK) {
    const struct link link = {.rssi = status->signal_dbm};
    attempt = JOIN_DONE; linked = 1;
    wifi_system_link(1);
    wifi_system_event(WIFI_EVENT_SSID, NULL, 0);
    wifi_system_event(WIFI_EVENT_BSSID, NULL, 0);
    wifi_system_event(WIFI_EVENT_JOINED, NULL, 0);                   // 不带数据，动态库会来读 ASSOCIATE_RESULT
    wifi_system_event(WIFI_EVENT_LINK, &link, sizeof(link));
  } else { attempt = JOIN_NONE; wifi_system_event(WIFI_EVENT_JOINED, NULL, 0); }
}
// 组件报告加入网络的结果。它发出消息以后，系统可能已经提出了别的请求，用序号和组件的状态认出过期的消息
static void joined(int result) {
  struct nw_wifi_status status;
  const int up = connected(&status), trying = status.state == NW_STA_AUTH || status.state == NW_STA_ASSOC || status.state == NW_STA_KEYS;
  if (result == NW_RES_OK ? !up : up || trying) return;
  if ((result == NW_RES_TIMEOUT && timed_connection ? timed_connection : serving_connection) != wanted_connection) return;
  // 连接以后更换密钥失败时，组件不报告断开，只报告一次失败
  if (attempt == JOIN_DONE && result != NW_RES_OK) return lose(1);
  if (attempt != JOIN_WAITING) return;
  // 被断开时，组件马上报告失败，连接过程随后才说出原因，例如密码不对。先记下，消息都处理完以后还没有别的原因，再由 wifi_system_check 报告
  if (result == NW_RES_REJECTED) refused = 1; else finish(result, &status);
}
// 组件先改变状态再报告断开。状态仍是连着的，说明断开的是以前的连接，现在的这个是后来建立的
static void lost(int reason) {
  struct nw_wifi_status status;
  if (serving_connection == wanted_connection && !connected(&status)) lose(reason);
}
// 打开失败时组件自己停在关闭状态，不另外通知，系统会一直显示为打开。替它报告以后，开关变回关闭，用户再打开一次就重做只属于无线的那些步骤。
// 依赖组件的一个做法：nw_wifi_power(1) 返回时状态已经是 IDLE，只有打开失败才变回 OFF（nw_mainline.c）。所以还在上电时看到的不是 OFF，不会误报
// 系统也可能自己马上再打开，所以连续失败几次以后不再报告，直到有一次能用
int wifi_system_check(void) {
  enum { MOST_REPORTS = 3 };
  struct nw_wifi_status status;
  wifi_system_lock();
  nw_wifi_status_get(&status);
  if (refused) finish(NW_RES_REJECTED, &status);
  const int failed = powered && status.state == NW_STA_OFF && !off_reported;
  if (status.state == NW_STA_SCANNING || status.state == NW_STA_UP) off_count = 0;
  if (failed) {
    off_reported = 1;
    lose(0);
    if (off_count < MOST_REPORTS) { off_count++; wifi_system_event(WIFI_EVENT_POWER, NULL, 0); }
  }
  wifi_system_unlock();
  return failed;
}
void wifi_system_began(void) { wifi_system_lock(); serving_connection = wanted_connection; wifi_system_unlock(); }
void wifi_system_timing(int on) { wifi_system_lock(); timed_connection = on ? wanted_connection : 0; wifi_system_unlock(); }
void wifi_system_joined(int result) { wifi_system_lock(); joined(result); wifi_system_unlock(); }
void wifi_system_lost(int reason) { wifi_system_lock(); lost(reason); wifi_system_unlock(); }
