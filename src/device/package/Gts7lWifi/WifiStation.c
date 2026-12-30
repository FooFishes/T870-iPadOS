// SPDX-License-Identifier: MIT
#include "WifiStation.h"
#include <string.h>
#include "WifiKeys.h"
#include "nw_abi.h"
#include "nw_control.h"

enum { suitePairwise = 0x000fac04, suiteTkip = 0x000fac02, suitePsk = 0x000fac02 };
enum state { stateIdle, stateSearching, stateAuthenticating, stateAssociating, stateHandshake, stateConnected };

// EAPOL-Key 帧里各部分的位置（IEEE 802.11 12.7.2）
enum { keyInformation = 5, keyLength = 7, keyReplay = 9, keyNonce = 17, keySequence = 65, keySignature = 81, keyDataLength = 97, keyData = 99 };
enum { infoAes = 2, infoPairwise = 1 << 3, infoInstall = 1 << 6, infoAck = 1 << 7, infoSigned = 1 << 8, infoSecure = 1 << 9, infoError = 1 << 10,
       infoRequest = 1 << 11, infoEncrypted = 1 << 12 };

static struct {
  const struct station_port *port;
  uint64_t session, generation;
  uint32_t sequence, step;                                   // step 是当前这一步的请求，更早的请求的回答不再有意义
  enum state state;
  int listing, scanned;                                      // 正在逐个读取网络、已经为这次加入扫描过

  // 要加入的网络
  uint8_t ssid[32], ssidLength, wantedAp[6], anyAp, secured, master[32];
  // 选中的接入点
  int found, signal, unsupported;
  uint8_t ap[6], apSecurity[128], apSecurityLength, own[6];
  uint32_t frequency, group;
  struct nw_bss_info network;
  uint8_t security[22];                                      // 我们在关联和握手里声明的加密方式

  // 握手
  // 新一轮握手的密钥先放在 next，接入点证明自己知道主密钥以后才换到 current
  uint8_t stationNonce[32], apNonce[32], next[48], current[48], replay[8], groupKey[32], groupLength, groupIndex;
  int haveNext, haveReplay, installed;
} s;

// ---- 请求 ----

static int begin(struct nw_control_builder *b, void *bytes, size_t size, unsigned operation) {
  return nw_control_begin(b, bytes, size, NW_CONTROL_REQUEST, operation, ++s.sequence, s.session, s.generation, 0);
}
static int send(const struct nw_control_builder *b) { return s.port->request(b->bytes, b->length); }

static void ask_state(void) {
  uint8_t bytes[64];
  struct nw_control_builder b;
  if (!begin(&b, bytes, sizeof(bytes), NW_CONTROL_INFO)) send(&b);
}

// 一条空的名称表示询问所有网络；指定了名称时另外点名询问它，隐藏的网络只回答点名的询问
static int scan(const uint8_t *ssid, size_t length) {
  uint8_t bytes[256], names[66] = {0};
  struct nw_control_builder b;
  if (length > 32) length = 0;
  names[33] = (uint8_t)length;
  if (length) memcpy(names + 34, ssid, length);
  return begin(&b, bytes, sizeof(bytes), NW_CONTROL_SCAN) || nw_control_put(&b, NW_CONTROL_ATTR_SCAN_SSIDS, names, length ? 66 : 33) ||
         nw_control_put(&b, NW_CONTROL_ATTR_SCAN_FREQUENCIES, "", 0) || nw_control_put(&b, NW_CONTROL_ATTR_IE, "", 0) || send(&b);
}

static int ask_network(uint32_t index) {
  uint8_t bytes[64];
  struct nw_control_builder b;
  if (begin(&b, bytes, sizeof(bytes), NW_CONTROL_GET_BSS)) return -1;
  s.step = s.sequence;
  return nw_control_put_u32(&b, NW_CONTROL_ATTR_BSS_INDEX, index) || send(&b);
}

static void report(unsigned result) {
  uint8_t bytes[64];
  struct nw_control_builder b;
  if (!begin(&b, bytes, sizeof(bytes), NW_CONTROL_REPORT_RESULT) && !nw_control_put_u32(&b, NW_CONTROL_ATTR_STATUS_CODE, result)) send(&b);
}

static int put_network(struct nw_control_builder *b) {
  return nw_control_put(b, NW_CONTROL_ATTR_BSSID, s.ap, 6) || nw_control_put(b, NW_CONTROL_ATTR_SSID, s.ssid, s.ssidLength) ||
         nw_control_put_u32(b, NW_CONTROL_ATTR_FREQUENCY, s.frequency);
}

static int leave(unsigned reason) {
  uint8_t bytes[96];
  struct nw_control_builder b;
  return begin(&b, bytes, sizeof(bytes), NW_CONTROL_DEAUTHENTICATE) || nw_control_put(&b, NW_CONTROL_ATTR_BSSID, s.ap, 6) ||
         nw_control_put_u32(&b, NW_CONTROL_ATTR_REASON, reason) || send(&b);
}

static int open_port(void) {
  uint8_t bytes[64];
  struct nw_control_builder b;
  return begin(&b, bytes, sizeof(bytes), NW_CONTROL_SET_PORT) || nw_control_put_u32(&b, NW_CONTROL_ATTR_AUTHORIZED, 1) || send(&b);
}

static int install(uint32_t cipher, uint32_t index, uint32_t flags, const uint8_t *key, size_t length, const uint8_t *sequence) {
  uint8_t bytes[256];
  struct nw_control_builder b;
  const int failed = begin(&b, bytes, sizeof(bytes), NW_CONTROL_SET_KEY) || nw_control_put_u32(&b, NW_CONTROL_ATTR_KEY_INDEX, index) ||
    nw_control_put_u32(&b, NW_CONTROL_ATTR_KEY_FLAGS, flags) || nw_control_put_u32(&b, NW_CONTROL_ATTR_CIPHER, cipher) ||
    (flags & NW_CONTROL_KEY_PAIRWISE && nw_control_put(&b, NW_CONTROL_ATTR_BSSID, s.ap, 6)) || nw_control_put(&b, NW_CONTROL_ATTR_KEY, key, length) ||
    nw_control_put(&b, NW_CONTROL_ATTR_KEY_SEQUENCE, sequence, 6) || send(&b);
  keys_wipe(bytes, sizeof(bytes));
  return failed;
}

// ---- 选择接入点 ----

static uint32_t suite_at(const uint8_t *bytes) { return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | bytes[3]; }

static const uint8_t *element(const uint8_t *bytes, size_t length, uint8_t wanted, size_t *size) {
  for (size_t at = 0; at + 2 <= length && at + 2 + bytes[at + 1] <= length; at += 2u + bytes[at + 1])
    if (bytes[at] == wanted) { *size = 2u + bytes[at + 1]; return bytes + at; }
  return NULL;
}

// 接入点声明的加密方式里有没有我们支持的：数据用 CCMP，认证用预共享密钥，不强制管理帧保护
static int security_supported(const uint8_t *rsn, size_t size, uint32_t *group) {
  const uint8_t *at = rsn + 2, *end = rsn + size;
  int pairwise = 0, psk = 0;
  if (end - at < 8 || at[0] != 1 || at[1]) return 0;
  *group = suite_at(at + 2);
  if (*group != suitePairwise && *group != suiteTkip) return 0;
  at += 6;
  for (unsigned count = at[0] | (unsigned)at[1] << 8, i = (at += 2, 0); i < count; i++, at += 4) {
    if (end - at < 4) return 0;
    if (suite_at(at) == suitePairwise) pairwise = 1;
  }
  if (end - at < 2) return 0;
  for (unsigned count = at[0] | (unsigned)at[1] << 8, i = (at += 2, 0); i < count; i++, at += 4) {
    if (end - at < 4) return 0;
    if (suite_at(at) == suitePsk) psk = 1;
  }
  return pairwise && psk && !(end - at >= 2 && at[0] & 1 << 6);
}

static void consider(const struct nw_control_view *view) {
  size_t length = 0, size = 0;
  uint32_t frequency, signal, capability = 0, group = 0;
  const uint8_t *ap = nw_control_get(view, NW_CONTROL_ATTR_BSSID, &length);
  if (!ap || length != 6 || (!s.anyAp && memcmp(ap, s.wantedAp, 6))) return;
  const uint8_t *elements = nw_control_get(view, NW_CONTROL_ATTR_IE, &length);
  if (!elements || nw_control_get_u32(view, NW_CONTROL_ATTR_FREQUENCY, &frequency) || nw_control_get_u32(view, NW_CONTROL_ATTR_SIGNAL, &signal)) return;
  nw_control_get_u32(view, NW_CONTROL_ATTR_CAPABILITY, &capability);
  const uint8_t *name = element(elements, length, 0, &size);
  if (!name || size != 2u + s.ssidLength || memcmp(name + 2, s.ssid, s.ssidLength)) return;
  const uint8_t *rsn = element(elements, length, 48, &size);
  const int private = capability >> 4 & 1;
  if (s.secured ? !rsn || size > sizeof(s.apSecurity) || !security_supported(rsn, size, &group) : rsn || private) { s.unsupported = 1; return; }
  if (s.found && (int32_t)signal <= s.signal) return;
  s.found = 1; s.signal = (int32_t)signal; s.frequency = frequency; s.group = group;
  memcpy(s.ap, ap, 6);
  s.apSecurityLength = s.secured ? (uint8_t)size : 0;
  uint32_t interval = 0, age = 0;
  nw_control_get_u32(view, NW_CONTROL_ATTR_BEACON_INTERVAL, &interval);
  nw_control_get_u32(view, NW_CONTROL_ATTR_AGE, &age);
  s.network = (struct nw_bss_info){.ssid_len = s.ssidLength, .freq_mhz = frequency, .signal_dbm = (int8_t)s.signal, .caps = (uint16_t)capability,
                                   .beacon_int = (uint16_t)interval, .age_ms = age};
  s.network.ie_len = (uint16_t)(length < sizeof(s.network.ie) ? length : sizeof(s.network.ie));
  memcpy(s.network.bssid, ap, 6);
  memcpy(s.network.ssid, s.ssid, s.ssidLength);
  memcpy(s.network.ie, elements, s.network.ie_len);
  if (s.secured) memcpy(s.apSecurity, rsn, size);
}

static void stop(unsigned result) {
  if (s.state == stateHandshake) leave(3);
  s.state = stateIdle; s.listing = 0;
  keys_wipe(s.master, sizeof(s.master)); keys_wipe(s.next, sizeof(s.next)); keys_wipe(s.current, sizeof(s.current)); keys_wipe(s.groupKey, sizeof(s.groupKey));
  if (result) { s.port->log(4, "station: join failed, %u", result); report(result); }
}

static void search(void) {
  s.state = stateSearching; s.found = s.unsupported = 0; s.listing = 1;
  if (ask_network(0)) stop(NW_CONTROL_DRIVER_FAILED);
}

static void searched(void) {
  uint8_t bytes[192];
  struct nw_control_builder b;
  s.listing = 0;
  if (!s.found && !s.scanned) {
    s.scanned = 1;
    if (scan(s.ssid, s.ssidLength)) stop(NW_CONTROL_DRIVER_FAILED);
    s.step = s.sequence;
    return;
  }
  if (!s.found) return stop(s.unsupported ? NW_CONTROL_UNSUPPORTED : NW_CONTROL_NOT_FOUND);
  s.port->log(6, "station: joining at %u MHz, %d dBm, %s", s.frequency, s.signal, !s.secured ? "open" : s.group == suiteTkip ? "WPA2 with TKIP group key" : "WPA2");
  s.port->chosen(&s.network);
  s.state = stateAuthenticating;
  if (begin(&b, bytes, sizeof(bytes), NW_CONTROL_AUTHENTICATE) || put_network(&b) || nw_control_put_u32(&b, NW_CONTROL_ATTR_AUTH_TYPE, 0) || send(&b))
    stop(NW_CONTROL_DRIVER_FAILED);
  else s.step = s.sequence;
}

static void join(const struct nw_control_view *view) {
  size_t length = 0;
  const uint8_t *ssid = nw_control_get(view, NW_CONTROL_ATTR_SSID, &length);
  s.port->began();
  s.state = stateIdle; s.listing = s.scanned = s.haveNext = s.haveReplay = s.installed = 0; s.groupLength = 0;
  ask_state();                                                 // 握手要用到自己的地址
  if (!ssid || !length || length > 32) return report(NW_CONTROL_INVALID);
  memcpy(s.ssid, ssid, length); s.ssidLength = (uint8_t)length;
  const uint8_t *ap = nw_control_get(view, NW_CONTROL_ATTR_BSSID, &length);
  s.anyAp = !ap || length != 6;
  if (!s.anyAp) memcpy(s.wantedAp, ap, 6);
  const char *password = nw_control_get(view, NW_CONTROL_ATTR_PASSWORD, &length);
  s.secured = password && length;
  if (s.secured && length == 64) {                             // 已经算好的主密钥，写成十六进制
    for (size_t i = 0; i < 64; i++) {
      const char c = password[i];
      const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
      if (digit < 0) return stop(NW_CONTROL_AUTH_FAILED);
      s.master[i / 2] = (uint8_t)(s.master[i / 2] << 4 | digit);
    }
  } else if (s.secured) {
    if (length < 8 || length > 63) return stop(NW_CONTROL_AUTH_FAILED);
    keys_from_password(password, length, s.ssid, s.ssidLength, s.master);
  }
  search();
}

static void associate(void) {
  uint8_t bytes[320];
  struct nw_control_builder b;
  const uint8_t security[22] = {48, 20, 1, 0, 0, 0x0f, 0xac, (uint8_t)s.group, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0};
  memcpy(s.security, security, sizeof(security));
  s.state = stateAssociating;
  if (begin(&b, bytes, sizeof(bytes), NW_CONTROL_ASSOCIATE) || put_network(&b) || nw_control_put_u32(&b, NW_CONTROL_ATTR_PAIRWISE_CIPHER, s.secured ? suitePairwise : 0) ||
      nw_control_put_u32(&b, NW_CONTROL_ATTR_GROUP_CIPHER, s.secured ? s.group : 0) || nw_control_put_u32(&b, NW_CONTROL_ATTR_AKM, s.secured ? suitePsk : 0) ||
      nw_control_put_u32(&b, NW_CONTROL_ATTR_MFP, 0) || nw_control_put(&b, NW_CONTROL_ATTR_IE, s.security, s.secured ? sizeof(s.security) : 0) || send(&b))
    stop(NW_CONTROL_DRIVER_FAILED);
  else s.step = s.sequence;
}

// ---- 握手 ----

static unsigned big16(const uint8_t *bytes) { return (unsigned)bytes[0] << 8 | bytes[1]; }

static int send_key_frame(const uint8_t *key, unsigned information, const uint8_t *replay, const uint8_t *nonce, const uint8_t *data, size_t length) {
  uint8_t frame[keyData + 64] = {1, 3, 0, 0, 2}, bytes[384], signature[20];
  struct nw_control_builder b;
  const size_t size = keyData + length;
  if (length > 64) return -1;
  frame[2] = (uint8_t)((size - 4) >> 8); frame[3] = (uint8_t)(size - 4);
  frame[keyInformation] = (uint8_t)(information >> 8); frame[keyInformation + 1] = (uint8_t)information;
  memcpy(frame + keyReplay, replay, 8);
  if (nonce) memcpy(frame + keyNonce, nonce, 32);
  frame[keyDataLength + 1] = (uint8_t)length;
  if (length) memcpy(frame + keyData, data, length);
  keys_hmac_sha1(key, 16, frame, size, signature);
  memcpy(frame + keySignature, signature, 16);
  // 密钥装好以前只能明文发送，之后（更换密钥时）必须加密
  return begin(&b, bytes, sizeof(bytes), NW_CONTROL_TX_EAPOL) || nw_control_put(&b, NW_CONTROL_ATTR_BSSID, s.ap, 6) || nw_control_put_u32(&b, NW_CONTROL_ATTR_ETHERTYPE, 0x888e) ||
         nw_control_put_u32(&b, NW_CONTROL_ATTR_NO_ENCRYPT, !s.installed) || nw_control_put(&b, NW_CONTROL_ATTR_EAPOL, frame, size) || send(&b);
}

static int signature_good(const uint8_t *key, const uint8_t *frame, size_t size) {
  uint8_t copy[1024], signature[20];
  if (size > sizeof(copy)) return 0;
  memcpy(copy, frame, size); memset(copy + keySignature, 0, 16);
  keys_hmac_sha1(key, 16, copy, size, signature);
  const int good = keys_equal(signature, frame + keySignature, 16);
  keys_wipe(signature, sizeof(signature));
  return good;
}

// 广播用的密钥放在一个 00-0F-AC:1 的项目里。同一把密钥不重复安装：重复安装会把计数清零，使旧的数据可以重放
static int take_group_key(const uint8_t *plain, size_t length, const uint8_t *sequence) {
  const size_t wanted = s.group == suiteTkip ? 32 : 16;
  for (size_t at = 0; at + 2 <= length && at + 2 + plain[at + 1] <= length; at += 2u + plain[at + 1]) {
    const uint8_t *item = plain + at + 2;
    const size_t size = plain[at + 1];
    if (plain[at] == 0xdd && !size) break;                       // 后面是填充
    if (plain[at] != 0xdd || size < 6 || suite_at(item) != 0x000fac01) continue;
    if (size - 6 != wanted) return -1;
    const uint8_t index = item[4] & 3;
    uint8_t key[32];
    memcpy(key, item + 6, wanted);
    // TKIP 的后半是两个方向的校验密钥，标准里按接入点的方向排列，cfg80211 按我们的方向
    if (s.group == suiteTkip) { memcpy(key + 16, item + 6 + 24, 8); memcpy(key + 24, item + 6 + 16, 8); }
    int failed = 0;
    if (s.groupLength != wanted || s.groupIndex != index || !keys_equal(s.groupKey, key, wanted)) {
      failed = install(s.group, index, 0, key, wanted, sequence);
      if (!failed) { memcpy(s.groupKey, key, wanted); s.groupLength = (uint8_t)wanted; s.groupIndex = index; }
    }
    keys_wipe(key, sizeof(key));
    return failed;
  }
  return -1;
}

static void first_message(const uint8_t *frame) {
  // 接入点重发时随机数不变，我们的也不变，双方的结果才会一致
  if (!s.haveNext || memcmp(s.apNonce, frame + keyNonce, 32)) {
    s.port->random(s.stationNonce, 32);
    memcpy(s.apNonce, frame + keyNonce, 32);
    keys_for_session(s.master, s.own, s.ap, s.stationNonce, s.apNonce, s.next);
    s.haveNext = 1;
  }
  const int failed = send_key_frame(s.next, infoAes | infoPairwise | infoSigned, frame + keyReplay, s.stationNonce, s.security, sizeof(s.security));
  s.port->log(6, "station: handshake message 1, answer %s", failed ? "not sent" : "sent");
}

static int third_message(const uint8_t *frame, const uint8_t *plain, size_t length) {
  static const uint8_t none[6];
  size_t size = 0;
  const uint8_t *rsn = element(plain, length, 48, &size);
  // 接入点在这里重复一遍它声明的加密方式。和广播里的不同，说明有人改动过广播
  s.port->log(6, "station: handshake message 3");
  if (memcmp(s.apNonce, frame + keyNonce, 32) || !rsn || size != s.apSecurityLength || memcmp(rsn, s.apSecurity, size)) {
    s.port->log(4, "station: message 3 repeats other security settings, %u bytes instead of %u", rsn ? (unsigned)size : 0, s.apSecurityLength);
    return -1;
  }
  if (send_key_frame(s.next, infoAes | infoPairwise | infoSigned | infoSecure, frame + keyReplay, NULL, NULL, 0)) return -1;
  // 接入点没有收到回答时会重发，这时不能重新安装
  if (!s.installed || !keys_equal(s.current, s.next, sizeof(s.next))) {
    if (install(suitePairwise, 0, NW_CONTROL_KEY_PAIRWISE | NW_CONTROL_KEY_DEFAULT_TX, s.next + 32, 16, none)) return -1;
    memcpy(s.current, s.next, sizeof(s.next));
  }
  if (take_group_key(plain, length, frame + keySequence)) return -1;
  s.installed = 1;
  if (s.state != stateHandshake) return 0;
  s.state = stateConnected;
  s.port->log(6, "station: keys installed");
  return open_port();
}

static void key_frame(const uint8_t *frame, size_t length, int encrypted) {
  uint8_t plain[512];
  if (!s.secured || (s.state != stateHandshake && s.state != stateConnected) || length < keyData || frame[1] != 3 || frame[4] != 2) return;
  const size_t size = 4u + big16(frame + 2), dataLength = big16(frame + keyDataLength);
  const unsigned information = big16(frame + keyInformation);
  if (size > length || size < keyData + dataLength || (information & 7) != infoAes || !(information & infoAck) || information & (infoError | infoRequest)) return;
  if (s.haveReplay && memcmp(frame + keyReplay, s.replay, 8) <= 0) return;
  const int pairwise = (information & infoPairwise) != 0;
  if (!(information & infoSigned)) {
    if (pairwise && (encrypted || !s.installed)) first_message(frame);      // 连接以后，没有加密又没有签名的消息谁都能伪造
    return;
  }
  const uint8_t *key = pairwise ? s.next : s.current;
  if (!(pairwise ? s.haveNext : s.installed) || !signature_good(key, frame, size)) { s.port->log(4, "station: key frame with a wrong signature"); return; }
  memcpy(s.replay, frame + keyReplay, 8); s.haveReplay = 1;
  if (!(information & infoEncrypted) || dataLength > sizeof(plain) || keys_unwrap(key + 16, frame + keyData, dataLength, plain)) return;
  int failed = 0;
  if (pairwise) failed = third_message(frame, plain, dataLength - 8);
  else {
    failed = take_group_key(plain, dataLength - 8, frame + keySequence);
    if (!failed) failed = send_key_frame(key, infoAes | infoSigned | infoSecure, frame + keyReplay, NULL, NULL, 0);
  }
  keys_wipe(plain, sizeof(plain));
  if (failed) { s.port->log(4, "station: the key exchange failed"); s.state = stateHandshake; stop(NW_CONTROL_DRIVER_FAILED); }
}

// ---- 收到的消息 ----

void station_start(const struct station_port *port, uint64_t session) {
  memset(&s, 0, sizeof(s));
  s.port = port; s.session = session;
  ask_state();
}

static void reply(const struct nw_control_view *view) {
  const int status = view->header.status, mine = view->header.sequence == s.step;
  size_t length = 0;
  switch (view->header.operation) {
  case NW_CONTROL_INFO: {
    const uint8_t *own = nw_control_get(view, NW_CONTROL_ATTR_MAC, &length);
    if (!status && own && length == 6) memcpy(s.own, own, 6);
    return;
  }
  case NW_CONTROL_GET_BSS:
    if (!s.listing || !mine) return;
    if (status) return searched();
    consider(view);
    if (ask_network((uint32_t)s.listing++)) stop(NW_CONTROL_DRIVER_FAILED);
    return;
  // 别的扫描正在进行时不算失败，它结束后一样会有通知
  case NW_CONTROL_SCAN: if (status && status != NW_CONTROL_BUSY && mine && s.state == stateSearching) stop((unsigned)status); return;
  case NW_CONTROL_AUTHENTICATE: if (status && mine && s.state == stateAuthenticating) stop((unsigned)status); return;
  case NW_CONTROL_ASSOCIATE: if (status && mine && s.state == stateAssociating) stop((unsigned)status); return;
  case NW_CONTROL_SET_KEY: case NW_CONTROL_SET_PORT: case NW_CONTROL_TX_EAPOL:
    if (status && s.state >= stateHandshake) { s.port->log(4, "station: request %u failed, %d", view->header.operation, status); s.state = stateHandshake; stop((unsigned)status); }
    return;
  default: return;
  }
}

// 断开的是不是现在的连接。换网络时，前一个接入点的断开可能在新的加入开始以后才报告，不能让新的加入停下来
static int about_this_ap(const struct nw_control_view *view) {
  static const uint8_t none[6];
  size_t length = 0;
  const uint8_t *from = nw_control_get(view, NW_CONTROL_ATTR_BSSID, &length);
  return s.state != stateSearching && (!from || length != 6 || !memcmp(from, none, 6) || !memcmp(from, s.ap, 6));
}

static void event(const struct nw_control_view *view) {
  size_t length = 0;
  uint32_t value = 0;
  const uint8_t *bytes;
  switch (view->header.operation) {
  case NW_CONTROL_READY: return ask_state();
  case NW_CONTROL_SCAN_REQUEST:
    bytes = nw_control_get(view, NW_CONTROL_ATTR_SSID, &length);
    scan(bytes, bytes ? length : 0);
    return;
  case NW_CONTROL_JOIN_REQUEST: return join(view);
  case NW_CONTROL_DISCONNECT_REQUEST: case NW_CONTROL_POWER_REQUEST: s.state = stateIdle; return stop(0);
  case NW_CONTROL_SCAN_DONE: if (s.state == stateSearching && !s.listing) search(); return;
  case NW_CONTROL_AUTH_FRAME:
    bytes = nw_control_get(view, NW_CONTROL_ATTR_FRAME, &length);
    if (s.state != stateAuthenticating || !bytes || length < 30 || memcmp(bytes + 16, s.ap, 6)) return;
    if (bytes[28] | bytes[29]) { s.port->log(4, "station: authentication refused, status %u", bytes[28] | (unsigned)bytes[29] << 8); return stop(NW_CONTROL_AUTH_FAILED); }
    return associate();
  case NW_CONTROL_AUTH_TIMEOUT: if (s.state == stateAuthenticating) stop(NW_CONTROL_TIMED_OUT); return;
  case NW_CONTROL_ASSOC_TIMEOUT: if (s.state == stateAssociating) stop(NW_CONTROL_TIMED_OUT); return;
  case NW_CONTROL_ASSOC_RESULT:
    if (s.state != stateAssociating) return;
    if (nw_control_get_u32(view, NW_CONTROL_ATTR_STATUS_CODE, &value) || value) { s.port->log(4, "station: association refused, status %u", value); return stop(NW_CONTROL_AUTH_FAILED); }
    if (s.secured) s.port->log(6, "station: associated, waiting for the handshake");
    s.state = s.secured ? stateHandshake : stateConnected;
    if (!s.secured && open_port()) stop(NW_CONTROL_DRIVER_FAILED);
    return;
  case NW_CONTROL_DISCONNECTED:
    nw_control_get_u32(view, NW_CONTROL_ATTR_REASON, &value);
    if (s.state != stateIdle && !about_this_ap(view)) { s.port->log(6, "station: the previous network was left, reason %u", value); return; }
    s.port->log(6, "station: disconnected, reason %u", value);
    if (s.state == stateIdle) return;
    // 握手中途被断开，几乎总是因为密码不对：接入点看到签名不符就不再回答
    if (s.state == stateHandshake) { s.state = stateIdle; return stop(NW_CONTROL_AUTH_FAILED); }
    s.state = stateIdle;
    return stop(0);
  case NW_CONTROL_RX_EAPOL: {
    const uint8_t *from = nw_control_get(view, NW_CONTROL_ATTR_BSSID, &length);
    if (!from || length != 6 || memcmp(from, s.ap, 6)) return;
    bytes = nw_control_get(view, NW_CONTROL_ATTR_EAPOL, &length);
    value = 1; nw_control_get_u32(view, NW_CONTROL_ATTR_NO_ENCRYPT, &value);
    if (bytes) key_frame(bytes, length, !value);
    return;
  }
  default: return;
  }
}

void station_receive(const void *bytes, size_t size) {
  struct nw_control_view view;
  if (nw_control_decode(bytes, size, &view) || view.header.session != s.session || view.header.generation < s.generation) return;
  s.generation = view.header.generation;
  if (view.header.kind == NW_CONTROL_EVENT) event(&view); else if (view.header.kind == NW_CONTROL_REPLY) reply(&view);
}
