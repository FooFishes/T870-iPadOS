// 在电脑上检查加入网络的过程。接入点一方用 wpa_supplicant 自己的加密函数实现，和 WifiKeys.c 没有共同的代码。编译方法见 run.sh
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "WifiKeys.h"
#include "WifiStation.h"
#include "nw_abi.h"
#include "nw_control.h"

// wpa_supplicant 的函数
int pbkdf2_sha1(const char *password, const uint8_t *ssid, size_t ssidLength, int iterations, uint8_t *result, size_t length);
int sha1_prf(const uint8_t *key, size_t keyLength, const char *label, const uint8_t *data, size_t length, uint8_t *result, size_t size);
int hmac_sha1(const uint8_t *key, size_t keyLength, const uint8_t *data, size_t length, uint8_t *result);
int aes_wrap(const uint8_t *key, size_t keyLength, int n, const uint8_t *plain, uint8_t *wrapped);
void forced_memzero(void *bytes, size_t length) { memset(bytes, 0, length); }      // 它们清除密钥时调用

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("%d: %s\n", __LINE__, #x); } } while (0)

// ---- 收到的请求 ----

enum { most = 32 };
static struct { uint8_t bytes[1024]; size_t length; struct nw_control_view view; } sent[most];
static unsigned sentCount;
static uint64_t generation = 1;
static int quiet = 1;

static int request(const void *bytes, size_t length) {
  if (sentCount == most || length > sizeof(sent[0].bytes)) abort();
  memcpy(sent[sentCount].bytes, bytes, length);
  sent[sentCount].length = length;
  if (nw_control_decode(sent[sentCount].bytes, length, &sent[sentCount].view)) abort();
  sentCount++;
  return 0;
}
static void randomBytes(void *bytes, size_t length) { for (size_t i = 0; i < length; i++) ((uint8_t *)bytes)[i] = (uint8_t)rand(); }
static void say(int level, const char *format, ...) {
  if (quiet) return;
  va_list arguments;
  va_start(arguments, format); printf("  [%d] ", level); vprintf(format, arguments); printf("\n"); va_end(arguments);
}
static struct nw_bss_info picked;
static void chosen(const struct nw_bss_info *network) { picked = *network; }
static unsigned began;
static void begin(void) { began++; }
static const struct station_port port = {request, randomBytes, say, begin, chosen};

static unsigned operation(unsigned n) { return n < sentCount ? sent[n].view.header.operation : 0; }
static const uint8_t *part(unsigned n, unsigned attribute, size_t *length) { return n < sentCount ? nw_control_get(&sent[n].view, attribute, length) : NULL; }
static uint32_t number(unsigned n, unsigned attribute) { uint32_t value = ~0u; if (n < sentCount) nw_control_get_u32(&sent[n].view, attribute, &value); return value; }

// ---- 发出的消息 ----

static uint8_t message[2048];
static struct nw_control_builder b;
static void open_message(unsigned kind, unsigned what, uint32_t sequence, int status) {
  if (nw_control_begin(&b, message, sizeof(message), kind, what, sequence, 7, generation, status)) abort();
}
static void deliver(void) { sentCount = 0; station_receive(message, b.length); }
static void event(unsigned what) { open_message(NW_CONTROL_EVENT, what, 1, 0); }
static void answer(unsigned n, int status) { open_message(NW_CONTROL_REPLY, sent[n].view.header.operation, sent[n].view.header.sequence, status); }

static const uint8_t own[6] = {2, 1, 2, 3, 4, 5}, near[6] = {2, 9, 9, 9, 9, 1}, far[6] = {2, 9, 9, 9, 9, 2};
static const char name[] = "home";
static const uint8_t rsnCcmp[22] = {48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0};
static uint8_t rsn[22];

static void put_network(const uint8_t *address, const char *ssid, int signal, const uint8_t *security, size_t length) {
  uint8_t elements[128];
  size_t size = 0;
  elements[size++] = 0; elements[size++] = (uint8_t)strlen(ssid);
  memcpy(elements + size, ssid, strlen(ssid)); size += strlen(ssid);
  if (length) memcpy(elements + size, security, length);
  size += length;
  nw_control_put(&b, NW_CONTROL_ATTR_BSSID, address, 6); nw_control_put_u32(&b, NW_CONTROL_ATTR_FREQUENCY, 5180);
  nw_control_put_u32(&b, NW_CONTROL_ATTR_SIGNAL, (uint32_t)signal); nw_control_put_u32(&b, NW_CONTROL_ATTR_CAPABILITY, length ? 0x11 : 1);
  nw_control_put(&b, NW_CONTROL_ATTR_IE, elements, size);
}

static void ask_join(const char *password) {
  generation++;
  event(NW_CONTROL_JOIN_REQUEST);
  nw_control_put(&b, NW_CONTROL_ATTR_SSID, name, strlen(name)); nw_control_put(&b, NW_CONTROL_ATTR_PASSWORD, password, strlen(password));
  deliver();
  CHECK(sentCount == 2 && operation(0) == NW_CONTROL_INFO && operation(1) == NW_CONTROL_GET_BSS && number(1, NW_CONTROL_ATTR_BSS_INDEX) == 0);
  const uint32_t listing = sent[1].view.header.sequence;
  answer(0, 0); nw_control_put(&b, NW_CONTROL_ATTR_MAC, own, 6); station_receive(message, b.length);
  open_message(NW_CONTROL_REPLY, NW_CONTROL_GET_BSS, listing, 0);
}

static void next_network(uint32_t index) { CHECK(sentCount == 1 && operation(0) == NW_CONTROL_GET_BSS && number(0, NW_CONTROL_ATTR_BSS_INDEX) == index); answer(0, 0); }

// 选网络、认证、关联，停在握手之前
static void reach_handshake(const char *password) {
  size_t length = 0;
  ask_join(password);
  put_network(far, name, -70, rsn, sizeof(rsn)); deliver();
  next_network(1); put_network(own, "other", -20, rsn, sizeof(rsn)); deliver();
  next_network(2); put_network(near, name, -50, rsn, sizeof(rsn)); deliver();
  next_network(3); put_network(far, name, -30, NULL, 0); deliver();               // 同名但不加密的冒充者
  CHECK(sentCount == 1 && operation(0) == NW_CONTROL_GET_BSS);
  answer(0, NW_CONTROL_NOT_FOUND); deliver();
  const uint8_t *ap = part(0, NW_CONTROL_ATTR_BSSID, &length);
  CHECK(sentCount == 1 && operation(0) == NW_CONTROL_AUTHENTICATE && ap && !memcmp(ap, near, 6) && number(0, NW_CONTROL_ATTR_FREQUENCY) == 5180);
  CHECK(!memcmp(picked.bssid, near, 6) && picked.ssid_len == strlen(name) && !memcmp(picked.ssid, name, strlen(name)) && picked.signal_dbm == -50 && picked.freq_mhz == 5180);
  CHECK(picked.ie_len == 2 + strlen(name) + sizeof(rsn) && !memcmp(picked.ie + 2 + strlen(name), rsn, sizeof(rsn)) && picked.caps == 0x11);
  uint8_t frame[30] = {0xb0};
  memcpy(frame + 4, own, 6); memcpy(frame + 10, near, 6); memcpy(frame + 16, near, 6);
  event(NW_CONTROL_AUTH_FRAME); nw_control_put(&b, NW_CONTROL_ATTR_FRAME, frame, sizeof(frame)); deliver();
  const uint8_t *security = part(0, NW_CONTROL_ATTR_IE, &length);
  CHECK(sentCount == 1 && operation(0) == NW_CONTROL_ASSOCIATE && security && length == 22 && !memcmp(security, rsn, 22) && number(0, NW_CONTROL_ATTR_AKM) == 0x000fac02);
  event(NW_CONTROL_ASSOC_RESULT); nw_control_put(&b, NW_CONTROL_ATTR_BSSID, near, 6); nw_control_put_u32(&b, NW_CONTROL_ATTR_STATUS_CODE, 0); deliver();
  CHECK(!sentCount);
}

// ---- 接入点 ----

static struct { uint8_t master[32], nonce[32], keys[48], replay; } ap;

static size_t key_frame(uint8_t *frame, unsigned information, const uint8_t *data, size_t length) {
  const size_t size = 99 + length;
  memset(frame, 0, size);
  frame[0] = 2; frame[1] = 3; frame[2] = (uint8_t)((size - 4) >> 8); frame[3] = (uint8_t)(size - 4); frame[4] = 2;
  frame[5] = (uint8_t)(information >> 8); frame[6] = (uint8_t)information; frame[8] = 16;
  frame[16] = ++ap.replay;
  if (information & 8) memcpy(frame + 17, ap.nonce, 32);
  frame[65] = 0x55;                                                               // 组密钥当前的计数
  frame[97] = (uint8_t)(length >> 8); frame[98] = (uint8_t)length;
  if (length) memcpy(frame + 99, data, length);
  uint8_t signature[20];
  if (information & 0x100) { hmac_sha1(ap.keys, 16, frame, size, signature); memcpy(frame + 81, signature, 16); }
  return size;
}
static void deliver_frame(const uint8_t *frame, size_t size, int encrypted) {
  event(NW_CONTROL_RX_EAPOL);
  nw_control_put(&b, NW_CONTROL_ATTR_BSSID, near, 6); nw_control_put_u32(&b, NW_CONTROL_ATTR_NO_ENCRYPT, !encrypted); nw_control_put(&b, NW_CONTROL_ATTR_EAPOL, frame, size);
  deliver();
}
// 组密钥消息的内容：可选的 RSN 声明、密钥、填充，然后加密
static size_t wrap_keys(uint8_t *wrapped, const uint8_t *security, const uint8_t *key, size_t keyLength, uint8_t index) {
  uint8_t plain[128] = {0};
  size_t size = 0;
  if (security) { memcpy(plain, security, 22); size = 22; }
  plain[size++] = 0xdd; plain[size++] = (uint8_t)(6 + keyLength); plain[size++] = 0; plain[size++] = 0x0f; plain[size++] = 0xac; plain[size++] = 1; plain[size++] = index; plain[size++] = 0;
  memcpy(plain + size, key, keyLength); size += keyLength;
  if (size % 8) { plain[size] = 0xdd; size = (size + 7) / 8 * 8; }
  if (aes_wrap(ap.keys + 16, 16, (int)(size / 8), plain, wrapped)) abort();
  return size + 8;
}
static int signed_by_station(unsigned n, unsigned information, uint8_t replay) {
  size_t length = 0;
  uint8_t copy[256], signature[20];
  const uint8_t *frame = part(n, NW_CONTROL_ATTR_EAPOL, &length);
  if (operation(n) != NW_CONTROL_TX_EAPOL || !frame || length > sizeof(copy) || number(n, NW_CONTROL_ATTR_ETHERTYPE) != 0x888e) return 0;
  memcpy(copy, frame, length); memset(copy + 81, 0, 16);
  hmac_sha1(ap.keys, 16, copy, length, signature);
  return !memcmp(signature, frame + 81, 16) && ((unsigned)frame[5] << 8 | frame[6]) == information && frame[16] == replay && length == 4u + frame[3];
}
static void first_and_second(const char *password) {
  uint8_t frame[256], data[76];
  size_t length = 0;
  pbkdf2_sha1(password, (const uint8_t *)name, strlen(name), 4096, ap.master, 32);
  randomBytes(ap.nonce, 32); ap.replay = 0;
  deliver_frame(frame, key_frame(frame, 0x8a, NULL, 0), 0);
  const uint8_t *second = part(0, NW_CONTROL_ATTR_EAPOL, &length);
  CHECK(sentCount == 1 && second && length == 99 + 22 && !memcmp(second + 99, rsn, 22) && number(0, NW_CONTROL_ATTR_NO_ENCRYPT) == 1);
  if (!second) return;
  const int order = memcmp(own, near, 6) < 0, nonces = memcmp(ap.nonce, second + 17, 32) < 0;
  memcpy(data, order ? own : near, 6); memcpy(data + 6, order ? near : own, 6);
  memcpy(data + 12, nonces ? ap.nonce : second + 17, 32); memcpy(data + 44, nonces ? second + 17 : ap.nonce, 32);
  sha1_prf(ap.master, 32, "Pairwise key expansion", data, sizeof(data), ap.keys, 48);
}

static uint8_t group[32], third[256];
static size_t thirdLength;
static void connect_all(const char *password) {
  uint8_t wrapped[160];
  size_t length = 0;
  const size_t groupSize = rsn[7] == 2 ? 32 : 16;
  reach_handshake(password);
  first_and_second(password);
  CHECK(signed_by_station(0, 0x10a, 1));
  randomBytes(group, sizeof(group));
  thirdLength = key_frame(third, 0x13ca, wrapped, wrap_keys(wrapped, rsn, group, groupSize, 1));
  deliver_frame(third, thirdLength, 0);
  CHECK(sentCount == 4 && signed_by_station(0, 0x30a, 2) && number(0, NW_CONTROL_ATTR_NO_ENCRYPT) == 1);
  const uint8_t *key = part(1, NW_CONTROL_ATTR_KEY, &length);
  CHECK(operation(1) == NW_CONTROL_SET_KEY && key && length == 16 && !memcmp(key, ap.keys + 32, 16) && number(1, NW_CONTROL_ATTR_KEY_FLAGS) == 3);
  key = part(2, NW_CONTROL_ATTR_KEY, &length);
  CHECK(operation(2) == NW_CONTROL_SET_KEY && key && length == groupSize && !memcmp(key, group, 16) && number(2, NW_CONTROL_ATTR_KEY_INDEX) == 1 && !number(2, NW_CONTROL_ATTR_KEY_FLAGS));
  if (groupSize == 32 && key) CHECK(!memcmp(key + 16, group + 24, 8) && !memcmp(key + 24, group + 16, 8));
  key = part(2, NW_CONTROL_ATTR_KEY_SEQUENCE, &length);
  CHECK(key && length == 6 && key[0] == 0x55);
  CHECK(operation(3) == NW_CONTROL_SET_PORT && number(3, NW_CONTROL_ATTR_AUTHORIZED) == 1);
}
static void change_group(uint8_t index) {
  uint8_t frame[256], wrapped[160];
  const size_t groupSize = rsn[7] == 2 ? 32 : 16;
  randomBytes(group, sizeof(group));
  deliver_frame(frame, key_frame(frame, 0x1382, wrapped, wrap_keys(wrapped, NULL, group, groupSize, index)), 1);
  CHECK(sentCount == 2 && operation(0) == NW_CONTROL_SET_KEY && number(0, NW_CONTROL_ATTR_KEY_INDEX) == index && signed_by_station(1, 0x302, ap.replay) &&
        !number(1, NW_CONTROL_ATTR_NO_ENCRYPT));
}

int main(void) {
  uint8_t result[48], expected[48], frame[512], wrapped[160], mine[32], theirs[32];
  size_t length = 0;

  // 标准文档里的例子：RFC 2202、IEEE 802.11 附录 J.4、RFC 3394
  static const uint8_t digest[20] = {0xef, 0xfc, 0xdf, 0x6a, 0xe5, 0xeb, 0x2f, 0xa2, 0xd2, 0x74, 0x16, 0xd5, 0xf1, 0x84, 0xdf, 0x9c, 0x25, 0x9a, 0x7c, 0x79};
  keys_hmac_sha1((const uint8_t *)"Jefe", 4, (const uint8_t *)"what do ya want for nothing?", 28, result);
  CHECK(!memcmp(result, digest, 20));
  static const uint8_t master[32] = {0xf4, 0x2c, 0x6f, 0xc5, 0x2d, 0xf0, 0xeb, 0xef, 0x9e, 0xbb, 0x4b, 0x90, 0xb3, 0x8a, 0x5f, 0x90,
                                     0x2e, 0x83, 0xfe, 0x1b, 0x13, 0x5a, 0x70, 0xe2, 0x3a, 0xed, 0x76, 0x2e, 0x97, 0x10, 0xa1, 0x2e};
  keys_from_password("password", 8, (const uint8_t *)"IEEE", 4, result);
  CHECK(!memcmp(result, master, 32));
  static const uint8_t cipher[24] = {0x1f, 0xa6, 0x8b, 0x0a, 0x81, 0x12, 0xb4, 0x47, 0xae, 0xf3, 0x4b, 0xd8, 0xfb, 0x5a, 0x7b, 0x82,
                                     0x9d, 0x3e, 0x86, 0x23, 0x71, 0xd2, 0xcf, 0xe5};
  uint8_t key[16];
  for (int i = 0; i < 16; i++) { key[i] = (uint8_t)i; expected[i] = (uint8_t)(i * 17); }
  CHECK(!keys_unwrap(key, cipher, 24, result) && !memcmp(result, expected, 16));

  // 随机内容和参考实现比较
  srand(2);
  for (int i = 0; i < 300; i++) {
    uint8_t data[200], a[6], c[6], prf[76];
    randomBytes(data, sizeof(data)); randomBytes(mine, 32); randomBytes(theirs, 32); randomBytes(a, 6); randomBytes(c, 6); randomBytes(key, 16);
    const size_t keyLength = (size_t)rand() % 100, dataLength = (size_t)rand() % 200;
    uint8_t longKey[100];
    randomBytes(longKey, sizeof(longKey));
    keys_hmac_sha1(longKey, keyLength, data, dataLength, result); hmac_sha1(longKey, keyLength, data, dataLength, expected);
    if (memcmp(result, expected, 20)) { CHECK(!"HMAC 不同"); break; }
    const int order = memcmp(a, c, 6) < 0, nonces = memcmp(mine, theirs, 32) < 0;
    memcpy(prf, order ? a : c, 6); memcpy(prf + 6, order ? c : a, 6); memcpy(prf + 12, nonces ? mine : theirs, 32); memcpy(prf + 44, nonces ? theirs : mine, 32);
    sha1_prf(data, 32, "Pairwise key expansion", prf, sizeof(prf), expected, 48);
    keys_for_session(data, a, c, mine, theirs, result);
    if (memcmp(result, expected, 48)) { CHECK(!"会话密钥不同"); break; }
    const int blocks = rand() % 10 + 2;
    uint8_t big[128], plain[128];
    aes_wrap(key, 16, blocks, data, big);
    if (keys_unwrap(key, big, (size_t)blocks * 8 + 8, plain) || memcmp(plain, data, (size_t)blocks * 8)) { CHECK(!"解开的内容不同"); break; }
    big[rand() % (blocks * 8 + 8)] ^= (uint8_t)(1 << rand() % 8);
    if (!keys_unwrap(key, big, (size_t)blocks * 8 + 8, plain)) { CHECK(!"接受了改动过的内容"); break; }
  }
  CHECK(1);

  // 开始时询问状态；扫描
  memcpy(rsn, rsnCcmp, sizeof(rsn));
  station_start(&port, 7);
  CHECK(sentCount == 1 && operation(0) == NW_CONTROL_INFO);
  event(NW_CONTROL_SCAN_REQUEST); deliver();
  CHECK(sentCount == 1 && operation(0) == NW_CONTROL_SCAN && part(0, NW_CONTROL_ATTR_SCAN_SSIDS, &length) && length == 33);

  // 完整的加入过程
  connect_all("correct horse");

  // 接入点重发第三条消息：回答，但不重新安装密钥
  thirdLength = key_frame(third, 0x13ca, wrapped, wrap_keys(wrapped, rsn, group, 16, 1));
  deliver_frame(third, thirdLength, 0);
  CHECK(sentCount == 1 && signed_by_station(0, 0x30a, 3));
  deliver_frame(third, thirdLength, 0);                                           // 原样重放
  CHECK(!sentCount);

  // 更换组密钥；伪造的第一条消息不影响它
  change_group(2);
  deliver_frame(frame, key_frame(frame, 0x8a, NULL, 0), 0);
  CHECK(!sentCount);
  change_group(1);
  // 内容改动过或签名不对的不理会
  length = key_frame(frame, 0x1382, wrapped, wrap_keys(wrapped, NULL, group, 16, 2));
  frame[120] ^= 1; deliver_frame(frame, length, 1);
  CHECK(!sentCount);

  // 接入点要求更换全部密钥（加密的第一条消息）
  randomBytes(ap.nonce, 32);
  deliver_frame(frame, key_frame(frame, 0x8a, NULL, 0), 1);
  CHECK(sentCount == 1 && operation(0) == NW_CONTROL_TX_EAPOL && !number(0, NW_CONTROL_ATTR_NO_ENCRYPT));

  // 组密钥是 TKIP 的网络
  rsn[7] = 2;
  connect_all("correct horse"); change_group(2);
  rsn[7] = 4;

  // 密码不对：签名对不上，接入点不再回答并断开
  reach_handshake("wrong password"); first_and_second("correct horse");
  CHECK(!signed_by_station(0, 0x10a, 1));
  event(NW_CONTROL_DISCONNECTED); nw_control_put(&b, NW_CONTROL_ATTR_BSSID, near, 6); nw_control_put_u32(&b, NW_CONTROL_ATTR_REASON, 15); deliver();
  CHECK(sentCount == 1 && operation(0) == NW_CONTROL_REPORT_RESULT && number(0, NW_CONTROL_ATTR_STATUS_CODE) == NW_CONTROL_AUTH_FAILED);

  // 换网络时，前一个接入点的断开晚到：新的加入照常进行，自己的接入点断开时仍然停止
  const unsigned before = began;
  ask_join("correct horse");
  CHECK(began == before + 1);
  event(NW_CONTROL_DISCONNECTED); nw_control_put(&b, NW_CONTROL_ATTR_BSSID, far, 6); nw_control_put_u32(&b, NW_CONTROL_ATTR_REASON, 3); deliver();
  CHECK(!sentCount);
  event(NW_CONTROL_DISCONNECTED); nw_control_put_u32(&b, NW_CONTROL_ATTR_REASON, 3); deliver();
  CHECK(!sentCount);
  reach_handshake("correct horse");
  event(NW_CONTROL_DISCONNECTED); nw_control_put(&b, NW_CONTROL_ATTR_BSSID, far, 6); nw_control_put_u32(&b, NW_CONTROL_ATTR_REASON, 3); deliver();
  CHECK(!sentCount);
  first_and_second("correct horse");
  CHECK(signed_by_station(0, 0x10a, 1));
  event(NW_CONTROL_DISCONNECTED); nw_control_put(&b, NW_CONTROL_ATTR_BSSID, "\0\0\0\0\0", 6); nw_control_put_u32(&b, NW_CONTROL_ATTR_REASON, 15); deliver();
  CHECK(sentCount == 1 && operation(0) == NW_CONTROL_REPORT_RESULT && number(0, NW_CONTROL_ATTR_STATUS_CODE) == NW_CONTROL_AUTH_FAILED);
  // 正在查看网络列表时晚到的断开，不影响接着查看
  ask_join("correct horse");
  const uint32_t listing = sent[1].view.header.sequence;
  event(NW_CONTROL_DISCONNECTED); nw_control_put(&b, NW_CONTROL_ATTR_BSSID, near, 6); nw_control_put_u32(&b, NW_CONTROL_ATTR_REASON, 3); deliver();
  open_message(NW_CONTROL_REPLY, NW_CONTROL_GET_BSS, listing, 0); put_network(near, name, -50, rsn, sizeof(rsn)); deliver();
  CHECK(sentCount == 1 && operation(0) == NW_CONTROL_GET_BSS && number(0, NW_CONTROL_ATTR_BSS_INDEX) == 1);

  // 广播里的加密方式被人改过：离开
  reach_handshake("correct horse"); first_and_second("correct horse");
  uint8_t changed[22];
  memcpy(changed, rsn, 22); changed[20] = 0x80;
  deliver_frame(frame, key_frame(frame, 0x13ca, wrapped, wrap_keys(wrapped, changed, group, 16, 1)), 0);
  CHECK(sentCount == 2 && operation(0) == NW_CONTROL_DEAUTHENTICATE && operation(1) == NW_CONTROL_REPORT_RESULT);

  // 找不到时扫描一次，还是没有才报告；只有不支持的网络时说明原因
  ask_join("correct horse"); b.length = 0; open_message(NW_CONTROL_REPLY, NW_CONTROL_GET_BSS, sent[1].view.header.sequence, NW_CONTROL_NOT_FOUND); deliver();
  CHECK(sentCount == 1 && operation(0) == NW_CONTROL_SCAN && part(0, NW_CONTROL_ATTR_SCAN_SSIDS, &length) && length == 66);
  answer(0, NW_CONTROL_BUSY); deliver();
  CHECK(!sentCount);
  event(NW_CONTROL_SCAN_DONE); deliver();
  static const uint8_t sae[22] = {48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 8, 0xc0, 0};
  next_network(0); put_network(near, name, -50, sae, sizeof(sae)); deliver();
  next_network(1); open_message(NW_CONTROL_REPLY, NW_CONTROL_GET_BSS, sent[0].view.header.sequence, NW_CONTROL_NOT_FOUND); deliver();
  CHECK(sentCount == 1 && operation(0) == NW_CONTROL_REPORT_RESULT && number(0, NW_CONTROL_ATTR_STATUS_CODE) == NW_CONTROL_UNSUPPORTED);

  // 随机改动各种消息：不能越界，也不能在没有正确签名时安装密钥
  for (int i = 0; i < 200000; i++) {
    if (i % 5000 == 0) { rsn[7] = i / 5000 % 2 ? 2 : 4; const int before = checks; station_start(&port, 7); connect_all("correct horse"); checks = before; }
    size_t size = key_frame(frame, rand() % 4 ? 0x1382 : rand() & 0xffff, wrapped, rand() % 3 ? wrap_keys(wrapped, NULL, group, rsn[7] == 2 ? 32 : 16, 2) : (size_t)rand() % 150);
    uint8_t before[512];
    memcpy(before, frame, size);
    for (int n = rand() % 3 + 1; n; n--) frame[4 + (size_t)rand() % (size - 4)] ^= (uint8_t)(1 << rand() % 8);
    if (!memcmp(before, frame, size)) continue;                                   // 同一位改了两次
    if (rand() % 4 == 0) size = (size_t)rand() % (size + 1);
    if (size < 4) continue;
    uint8_t *exact = malloc(size);                                                // 放在恰好大小的内存里，越界会被发现
    memcpy(exact, frame, size);
    deliver_frame(exact, size, 1);
    free(exact);
    for (unsigned n = 0; n < sentCount; n++) if (operation(n) == NW_CONTROL_SET_KEY) { CHECK(!"改动过的消息安装了密钥"); i = 1 << 30; break; }
    if (i % 7 == 0) {
      uint8_t copy[2048];
      event(NW_CONTROL_RX_EAPOL); nw_control_put(&b, NW_CONTROL_ATTR_IE, frame, (size_t)rand() % 200);
      memcpy(copy, message, b.length); copy[rand() % b.length] ^= (uint8_t)(1 << rand() % 8);
      sentCount = 0; station_receive(copy, b.length);
    }
  }
  // 随机的加密方式声明
  station_start(&port, 7);
  for (int i = 0; i < 100000; i++) {
    uint8_t random[40];
    memcpy(random, rsnCcmp, 22); random[1] = (uint8_t)(rand() % 38);
    for (int n = rand() % 4; n; n--) random[2 + rand() % 20] = (uint8_t)rand();
    const int before = checks;
    ask_join("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
    checks = before;
    put_network(near, name, -50, random, 2u + random[1]); deliver();
  }
  CHECK(1);
  printf("%d 项检查，%d 项失败\n", checks, failures);
  return failures != 0;
}
