// WifiSystem.c 的检查：用假的网卡和事件接收者，按系统动态库的读写方式使用每一项
#include "../WifiSystem.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;
#define CHECK(condition) do { checks++; if (!(condition)) { failures++; printf("失败 %s:%d %s\n", __FILE__, __LINE__, #condition); } } while (0)

static struct nw_bss_info air[3];
static int found, scans, joins, leaves, power = 1, link_up, refuse, asked;
static struct nw_wifi_status status = {.state = NW_STA_IDLE};
static uint8_t scan_name[32]; static size_t scan_length;
static char password[65]; static size_t password_length;
static struct { uint32_t code; uint8_t data[64]; size_t length; } events[16];
static int event_count;
static int held, unlocked;                                           // 正拿着锁、没有拿锁就改变状态的次数
static void reported(void);

int nw_wifi_scan(const uint8_t *ssid, size_t length) { scans++; scan_length = length; if (length) memcpy(scan_name, ssid, length); return refuse; }
int nw_wifi_bss_get(int index, struct nw_bss_info *out) { if (index < 0 || index >= found) return -2; *out = air[index]; return 0; }
int nw_wifi_connect(const uint8_t *ssid, size_t length, const uint8_t *bssid, const char *pass, size_t bytes) {
  (void)bssid; joins++; memset(password, 0, sizeof(password)); password_length = bytes; asked = !refuse;
  if (pass) memcpy(password, pass, bytes);
  status.ssid_len = (uint8_t)length; memcpy(status.ssid, ssid, length);
  return refuse;
}
void nw_wifi_disconnect(void) { leaves++; status.state = NW_STA_IDLE; }
void nw_wifi_power(int on) { power = on; status.state = on ? NW_STA_IDLE : NW_STA_OFF; }   // 和 nw_mainline.c 一样，返回时状态已经改变
void nw_wifi_status_get(struct nw_wifi_status *out) { *out = status; }
int wifi_system_channel(int index, struct wifi_channel *channel) {
  static const struct wifi_channel list[] = {{2412, 0, 0, 1, 0}, {2484, 1, 0, 0, 0}, {5180, 0, 0, 1, 1}, {5260, 1, 1, 1, 1}, {5825, 0, 0, 0, 0}, {5955, 0, 0, 1, 1}};
  if (index >= 6) return -1;
  *channel = list[index]; return 0;
}
static const char *country = NULL;
int wifi_system_country(uint8_t code[2]) { if (!country) return -1; memcpy(code, country, 2); return 0; }
void wifi_system_lock(void) { CHECK(!held); held = 1; }
void wifi_system_unlock(void) { CHECK(held); held = 0; }
void wifi_system_link(int up) { link_up = up; unlocked += !held; }
static uint8_t address[6], shown[6];                                 // 网卡下次使用的、系统看到的
void wifi_system_address(const uint8_t *wanted) { if (wanted) memcpy(address, wanted, 6); else memset(address, 0, 6); }
void wifi_system_address_changed(const uint8_t *now) { CHECK(!link_up); if (now) memcpy(shown, now, 6); else memset(shown, 0, 6); }
void wifi_system_event(uint32_t code, const void *data, size_t length) {
  events[event_count].code = code; events[event_count].length = length;
  if (length) memcpy(events[event_count].data, data, length);
  event_count++;
  if (code == 9) reported();
}

// 缓冲区按请求的长度分配，越界由检查工具发现
static uint8_t *box; static struct wifi_request request;
static int ask(int set, uint32_t type, const void *bytes, uint32_t length) {
  free(box); box = length ? calloc(1, length) : NULL;
  if (bytes && length) memcpy(box, bytes, length);
  request = (struct wifi_request){type, 0, length, box};
  return set ? wifi_system_set(&request) : wifi_system_get(&request);
}
// 网卡的线程取走加入请求，开始处理
static void begin(void) { CHECK(asked); asked = 0; wifi_system_began(); }
static uint32_t word(const uint8_t *bytes, unsigned at) { uint32_t v; memcpy(&v, bytes + at, 4); return v; }
static uint16_t half(const uint8_t *bytes, unsigned at) { uint16_t v; memcpy(&v, bytes + at, 2); return v; }

static void networks(void) {
  static const uint8_t elements[] = {0, 4, 'H', 'o', 'm', 'e', 1, 4, 0x82, 0x84, 0x8b, 0x96, 50, 2, 0x30, 0x6c, 48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 2, 0, 0, 221, 200, 1, 2};
  air[0] = (struct nw_bss_info){.bssid = {2, 1, 1, 1, 1, 1}, .ssid_len = 4, .ssid = "Home", .freq_mhz = 5180, .signal_dbm = -47, .caps = 0x411, .beacon_int = 100, .age_ms = 70, .ie_len = sizeof(elements)};
  memcpy(air[0].ie, elements, sizeof(elements));
  air[1] = (struct nw_bss_info){.bssid = {2, 2, 2, 2, 2, 2}, .freq_mhz = 2484, .signal_dbm = -90, .ie_len = 60000};
  memset(air[1].ie, 0xff, sizeof(air[1].ie));
  found = 2;
  CHECK(ask(0, 11, NULL, 1228) == 0);
  CHECK(word(box, 8) == 36 && word(box, 12) == (2 | 0x10 | 0x80) && half(box, 0x10) == 0 && (int16_t)half(box, 0x16) == -47);
  CHECK(half(box, 0x18) == 100 && half(box, 0x1a) == 0x411 && !memcmp(box + 0x1c, air[0].bssid, 6));
  CHECK(box[0x22] == 6 && word(box, 0x24) == 1 && word(box, 0x34) == 24 && word(box, 0x38) == 54);
  CHECK(box[0x60] == 4 && !memcmp(box + 0x61, "Home", 4) && word(box, 0x84) == 70);
  CHECK(half(box, 0x8a) == sizeof(elements) - 4 && !memcmp(box + 0x8c, elements, sizeof(elements) - 4));   // 去掉不完整的最后一个元素
  CHECK(ask(0, 11, NULL, 1228) == 0 && word(box, 8) == 14 && box[0x60] == 0 && half(box, 0x8a) == 257);
  CHECK(ask(0, 11, NULL, 1228) == 5);                                 // 结束
  CHECK(ask(0, 11, NULL, 1228) == 0 && word(box, 8) == 36);           // 从头再来
  wifi_system_scanned();
  CHECK(ask(0, 11, NULL, 1228) == 0 && word(box, 8) == 36);
  CHECK(ask(0, 11, NULL, 1227) == 22 && ask(0, 11, NULL, 0) == 22);
  CHECK(event_count == 1 && events[0].code == 10 && events[0].length == 4 && !word(events[0].data, 0));
  event_count = 0;
}

static void channel_table(void) {
  CHECK(ask(0, 207, NULL, 10015) == 22 && ask(0, 207, NULL, 0) == 22 && ask(0, 207, NULL, 10016) == 0);
  CHECK(word(box, 0) == 1 && half(box, 12) == 5 && request.length == 10016);
  static const uint8_t numbers[] = {1, 14, 36, 52, 165, 0}, radar[] = {0, 0, 0, 1, 0, 0}, passive[] = {0, 1, 0, 1, 0, 0}, wide40[] = {1, 0, 1, 1, 0, 0}, wide80[] = {0, 0, 1, 1, 0, 0};
  CHECK(!memcmp(box + 0x32e, numbers, 6) && !memcmp(box + 0x64e, radar, 6) && !memcmp(box + 0x7de, passive, 6) && !memcmp(box + 0x96e, wide40, 6) && !memcmp(box + 0xafe, wide80, 6));
  CHECK(ask(0, 51, NULL, 3) == 102);
  country = "CN";
  CHECK(ask(0, 51, NULL, 2) == 22 && ask(0, 51, NULL, 3) == 0 && !memcmp(box, "CN", 3));
  country = NULL;
}

static void scanning(void) {
  uint8_t scan[5520] = {0};
  CHECK(ask(1, 10, scan, 5520) == 0 && scans == 1 && scan_length == 0);
  scan[0x10] = 5; memcpy(scan + 0x14, "Cafe1", 5);
  CHECK(ask(1, 10, scan, 5520) == 0 && scan_length == 5 && !memcmp(scan_name, "Cafe1", 5));
  scan[0x10] = 0; scan[0x1314] = 1; scan[0x131c] = 3; memcpy(scan + 0x1320, "abc", 3);
  CHECK(ask(1, 10, scan, 5520) == 0 && scan_length == 3 && !memcmp(scan_name, "abc", 3));
  scan[0x131c] = 200;
  CHECK(ask(1, 10, scan, 5520) == 0 && scan_length == 0);
  CHECK(ask(1, 10, scan, 5519) == 22 && scans == 4);
  refuse = -1; CHECK(ask(1, 10, scan, 5520) == 16); refuse = 0;
}

static void joining(void) {
  uint8_t join[856] = {0};
  CHECK(ask(0, 1, NULL, 32) == 57 && ask(0, 9, NULL, 6) == 57 && ask(0, 103, NULL, 1228) == 57);
  join[0xc] = 4; memcpy(join + 0x10, "Home", 4); join[6] = 1; join[8] = 8;
  CHECK(ask(1, 20, join, 856) == 22 && joins == 0);                   // 没有密钥
  join[0x40] = 10; join[0x3c] = 8; memcpy(join + 0x48, "12345678", 8);
  CHECK(ask(1, 20, join, 856) == 0 && password_length == 8 && !memcmp(password, "12345678", 9));
  // 系统记住的网络只给算好的密钥：类型 6，32 字节
  join[0x40] = 6; join[0x3c] = 32; for (int i = 0; i < 32; i++) join[0x48 + i] = (uint8_t)(i * 7 + 2);
  CHECK(ask(1, 20, join, 856) == 0 && password_length == 64 && !memcmp(password, "020910", 6) && !memcmp(password + 62, "db", 2));
  join[0x3c] = 31; CHECK(ask(1, 20, join, 856) == 22); join[0x3c] = 32;
  char kind[96];
  const struct wifi_request described = {20, 0, 856, join};
  wifi_system_describe_join(&described, kind, sizeof(kind));
  CHECK(!strcmp(kind, "auth 1/0x8, key type 6 with 32 bytes, master key 0 bytes, flags 0"));
  joins = 1;
  join[0x1d4] = 32; for (int i = 0; i < 32; i++) join[0x1d8 + i] = (uint8_t)(i * 9 + 1);
  CHECK(ask(1, 20, join, 856) == 0 && password_length == 64 && !memcmp(password, "010a131c", 8) && !memcmp(password + 62, "18", 2));
  CHECK(joins == 2 && event_count == 0);
  static const uint8_t own[6] = {0x82, 1, 2, 3, 4, 5};
  CHECK(!memcmp(address, "\0\0\0\0\0", 6));                       // 没有标记时用网卡自己的地址
  memcpy(join + 0x1fc, own, 6); CHECK(ask(1, 20, join, 856) == 0 && !memcmp(address, "\0\0\0\0\0", 6));
  join[0x1d0] = 8; CHECK(ask(1, 20, join, 856) == 0 && !memcmp(address, own, 6));
  join[0x1fc] = 0x81; CHECK(ask(1, 20, join, 856) == 0 && !memcmp(address, "\0\0\0\0\0", 6));   // 组播地址不能用
  join[0x1fc] = 0x80; CHECK(ask(1, 20, join, 856) == 0 && !memcmp(address, "\0\0\0\0\0", 6));
  joins = 2;
  CHECK(ask(0, 106, NULL, 16) == 0 && word(box, 0) == 1 && (int32_t)word(box, 12) == -80 && ask(0, 106, NULL, 15) == 22);
  CHECK(!memcmp(address, shown, 6));
  begin();
  status.state = NW_STA_UP; status.signal_dbm = -47; status.freq_mhz = 5180; status.tx_rate_100kbps = 8667; memcpy(status.bssid, air[0].bssid, 6);
  wifi_system_joined(NW_RES_OK);
  CHECK(link_up && event_count == 4 && events[0].code == 2 && events[1].code == 3 && events[2].code == 9 && !events[2].length);
  CHECK(ask(0, 21, NULL, 0) == 0 && request.value == 1);
  CHECK(events[3].code == 4 && events[3].length == 32 && !events[3].data[0] && (int32_t)word(events[3].data, 4) == -47);
  CHECK(ask(0, 1, NULL, 32) == 0 && request.length == 4 && !memcmp(box, "Home", 4));
  CHECK(ask(0, 9, NULL, 6) == 0 && !memcmp(box, air[0].bssid, 6));
  CHECK(ask(0, 4, NULL, 16) == 0 && word(box, 8) == 36);
  CHECK(ask(0, 16, NULL, 52) == 0 && word(box, 4) == 1 && (int32_t)word(box, 12) == -47);
  CHECK(ask(0, 8, NULL, 0) == 0 && request.value == 866);
  CHECK(ask(0, 13, NULL, 8) == 0 && word(box, 4) == 4);
  CHECK(ask(0, 103, NULL, 1228) == 0 && box[0x60] == 4);
  // 连接的接入点不在扫描列表里
  struct nw_bss_info late = air[0];
  late.bssid[5] ^= 0x55; late.freq_mhz = 2412; late.signal_dbm = -53;
  memcpy(status.bssid, late.bssid, 6);
  CHECK(ask(0, 103, NULL, 1228) == 57);
  wifi_system_chosen(&late);
  CHECK(ask(0, 103, NULL, 1228) == 0 && box[0x60] == 4 && word(box, 8) == 1 && !memcmp(((const char *)box) + 0x61, "Home", 4));
  memcpy(status.bssid, air[0].bssid, 6);
  CHECK(ask(0, 103, NULL, 1228) == 0 && word(box, 8) == 36);
  event_count = 0;
  status.state = NW_STA_IDLE;
  wifi_system_lost(7);
  CHECK(!link_up && event_count == 3 && events[2].code == 4 && events[2].data[0] == 1 && events[2].data[0x10] == 1 && word(events[2].data, 0x14) == 7);
  wifi_system_lost(7);
  CHECK(event_count == 3);                                            // 只报告一次
  status.state = NW_STA_IDLE; event_count = 0;
  CHECK(ask(1, 20, join, 856) == 0 && event_count == 0);
  begin();
  wifi_system_joined(NW_RES_BAD_KEY);
  CHECK(!link_up && event_count == 1 && events[0].code == 9 && !events[0].length);
  CHECK(ask(0, 21, NULL, 0) == 0 && request.value == 21);
  event_count = 0;
  memset(join + 6, 0, 0xcc - 6); join[6] = 1; join[0xc] = 4;
  CHECK(ask(1, 20, join, 856) == 0 && password_length == 0);          // 没有密码的网络
  join[9] = 0x10; CHECK(ask(1, 20, join, 856) == 102);                // 只支持 WPA3 的网络
  join[9] = 0; join[0xc] = 33; CHECK(ask(1, 20, join, 856) == 22);
  join[0xc] = 4; CHECK(ask(1, 20, join, 855) == 22 && joins == 4);
}

// 组件的状态按 nw_mainline.c 的顺序改变：先改状态，再发消息；消息送到之前，系统可能又提出了请求
static uint32_t result_now(void) { ask(0, 21, NULL, 0); return request.value; }
static int radio(void) { ask(0, 19, NULL, 24); return (int)word(box, 8); }
static void order(void) {
  static const uint8_t own[6] = {0x82, 1, 2, 3, 4, 5}, other[6] = {0x86, 5, 4, 3, 2, 1}, none[6] = {0};
  uint32_t off[6] = {1, 1, 0}, on[6] = {1, 1, 1};
  uint8_t join[856] = {0};
  join[0xc] = 4; memcpy(join + 0x10, "Home", 4); join[6] = 1; join[0x1d0] = 8; memcpy(join + 0x1fc, own, 6);
  const uint8_t home[6] = {2, 1, 1, 1, 1, 1};

  // 连上以后换网络，请求被拒：原来的连接、地址和系统看到的状态都不变
  CHECK(ask(1, 20, join, 856) == 0);
  begin();
  status.state = NW_STA_UP; memcpy(status.bssid, home, 6);
  wifi_system_joined(NW_RES_OK);
  CHECK(link_up && !memcmp(shown, own, 6));
  event_count = 0; refuse = -1; memcpy(join + 0x1fc, other, 6);
  CHECK(ask(1, 20, join, 856) == 16 && link_up && event_count == 0 && !memcmp(address, own, 6) && !memcmp(shown, own, 6));
  join[0x1d0] = 0;
  CHECK(ask(1, 20, join, 856) == 16 && link_up && event_count == 0 && !memcmp(address, own, 6));
  CHECK(ask(0, 1, NULL, 32) == 0 && result_now() == 1);
  // 接受以后才报告断开，然后才更换地址
  refuse = 0;
  CHECK(ask(1, 20, join, 856) == 0 && !link_up && event_count == 3 && events[2].code == 4 && !events[2].data[0x10] && !memcmp(address, none, 6) && !memcmp(shown, none, 6));

  // 前一次加入的结果晚到，这时系统已经要求加入另一个网络
  status.state = NW_STA_AUTH; event_count = 0;
  wifi_system_joined(NW_RES_OK); wifi_system_joined(NW_RES_REJECTED); wifi_system_lost(3);
  CHECK(!link_up && event_count == 0 && result_now() == 1);
  // 网卡还没有开始处理新的请求，这时的失败说的是前一次，即使状态看不出来
  status.state = NW_STA_IDLE;
  wifi_system_joined(NW_RES_REJECTED); wifi_system_joined(NW_RES_BAD_KEY);
  CHECK(event_count == 0 && result_now() == 1);
  // 密码错误时先报告被断开，再报告确切的原因
  begin();
  wifi_system_joined(NW_RES_REJECTED);
  CHECK(event_count == 0);
  wifi_system_joined(NW_RES_BAD_KEY);
  CHECK(event_count == 1 && events[0].code == 9 && result_now() == 21);
  // 每个请求只有一个结果，之后的都不算
  wifi_system_check(); wifi_system_joined(NW_RES_REJECTED); wifi_system_check();
  status.state = NW_STA_UP; wifi_system_joined(NW_RES_OK); status.state = NW_STA_IDLE;
  CHECK(event_count == 1 && !link_up && result_now() == 21);
  // 没有更确切的原因，处理完以后照样报告
  CHECK(ask(1, 20, join, 856) == 0);
  begin(); event_count = 0;
  wifi_system_joined(NW_RES_REJECTED);
  CHECK(event_count == 0 && !wifi_system_check() && event_count == 1 && events[0].code == 9 && result_now() == 5);
  // 还没有报告，系统就换了网络、取消或者关闭：不必再说
  for (int i = 0; i < 3; i++) {
    CHECK(ask(1, 20, join, 856) == 0);
    begin();
    wifi_system_joined(NW_RES_REJECTED);
    CHECK(i == 0 ? !ask(1, 20, join, 856) : i == 1 ? !ask(1, 22, NULL, 0) : !ask(1, 19, off, 24) && !ask(1, 19, on, 24));
    status.state = NW_STA_IDLE; event_count = 0;
    wifi_system_check(); wifi_system_joined(NW_RES_BAD_KEY);
    CHECK(event_count == 0);
  }
  // 之后仍能加入
  CHECK(ask(1, 20, join, 856) == 0);
  begin();
  status.state = NW_STA_UP; event_count = 0;
  wifi_system_joined(NW_RES_OK);
  CHECK(link_up && event_count == 4 && result_now() == 1);
  // 新的连接已经建立，前一个连接的断开才送到：不能把新的连接当成断开
  event_count = 0;
  wifi_system_lost(3);
  CHECK(link_up && event_count == 0);
  // 连接以后更换密钥失败，组件只报告一次失败
  status.state = NW_STA_IDLE; event_count = 0;
  wifi_system_joined(NW_RES_FAILED);
  CHECK(!link_up && event_count == 3 && events[2].code == 4 && events[2].data[0x10] == 1);
  wifi_system_lost(3); wifi_system_joined(NW_RES_FAILED);
  CHECK(event_count == 3);

  // 一直没有开始处理，组件自己的期限到了：要告诉系统，否则它会一直等。只报告一次，之后的成功不算
  CHECK(ask(1, 20, join, 856) == 0);
  status.state = NW_STA_IDLE; event_count = 0;
  wifi_system_timing(1); wifi_system_joined(NW_RES_TIMEOUT); wifi_system_timing(0);
  CHECK(!link_up && event_count == 1 && events[0].code == 9 && result_now() == 9);
  begin();
  status.state = NW_STA_UP; wifi_system_joined(NW_RES_OK); status.state = NW_STA_IDLE;
  CHECK(!link_up && event_count == 1);
  // 组件认为前一次超时了，消息送到之前，系统又要求加入同一个网络，还没有开始处理：超时说的是前一次，新的还会成功
  CHECK(ask(1, 20, join, 856) == 0);
  begin(); event_count = 0;
  wifi_system_timing(1);
  CHECK(ask(1, 20, join, 856) == 0);
  wifi_system_joined(NW_RES_TIMEOUT); wifi_system_timing(0);
  wifi_system_joined(NW_RES_TIMEOUT);                                  // 连接过程自己的超时，说的也是前一次
  CHECK(event_count == 0);
  begin();
  status.state = NW_STA_UP; wifi_system_joined(NW_RES_OK);
  CHECK(link_up && event_count == 4 && result_now() == 1);
  status.state = NW_STA_IDLE; wifi_system_lost(3);
  CHECK(!link_up);

  // 关闭以后才送到的成功和失败，不管组件的状态有没有来得及改变
  for (int late = 0; late < 2; late++) {
    CHECK(ask(1, 20, join, 856) == 0);
    CHECK(ask(1, 19, off, 24) == 0);
    status.state = late ? NW_STA_UP : NW_STA_OFF; event_count = 0;
    wifi_system_joined(NW_RES_OK); wifi_system_joined(NW_RES_TIMEOUT);
    CHECK(!link_up && event_count == 0 && !radio());
    status.state = NW_STA_IDLE;
    CHECK(ask(1, 19, on, 24) == 0 && power && radio());
  }
  // 系统取消加入以后
  CHECK(ask(1, 20, join, 856) == 0 && ask(1, 22, NULL, 0) == 0);
  event_count = 0;
  wifi_system_joined(NW_RES_OK); wifi_system_joined(NW_RES_REJECTED);
  CHECK(!link_up && event_count == 0);

  // 打开失败时组件停在关闭状态：系统看到的是关闭，再要求打开一次就再试一次
  status.state = NW_STA_OFF; power = 0;
  CHECK(!radio() && ask(1, 19, on, 24) == 0 && power);
  status.state = NW_STA_IDLE; power = 0;
  CHECK(radio() && ask(1, 19, on, 24) == 0 && !power);               // 已经打开时不打扰网卡
  power = 1;

  // 打开以后才发现失败：告诉系统一次，它读到的是关闭；再打开一次就再试。系统自己不停地再打开时，只报告几次
  event_count = 0;
  CHECK(!wifi_system_check() && event_count == 0);
  for (int i = 0; i < 6; i++) {
    status.state = NW_STA_OFF; event_count = 0; power = 0;
    CHECK(wifi_system_check() && event_count == (i < 3) && !radio());
    CHECK(!wifi_system_check() && event_count == (i < 3));
    if (i < 3) CHECK(events[0].code == 1);
    CHECK(ask(1, 19, on, 24) == 0 && power);
    status.state = NW_STA_IDLE;
    CHECK(!wifi_system_check());
  }
  status.state = NW_STA_SCANNING; CHECK(!wifi_system_check());
  status.state = NW_STA_OFF; event_count = 0; CHECK(wifi_system_check() && event_count == 1);
  // 正在上电：组件返回时状态已经不是 OFF，不管要多久，都不能当成失败，开关不会自己跳回去。真的失败才变回 OFF
  for (int i = 0; i < 3; i++) {
    CHECK(ask(1, 19, off, 24) == 0 && status.state == NW_STA_OFF && ask(1, 19, on, 24) == 0 && status.state != NW_STA_OFF);
    event_count = 0;
    for (int wait = 0; wait < 1000; wait++) CHECK(!wifi_system_check());
    CHECK(event_count == 0 && radio());
    if (i == 1) status.state = NW_STA_SCANNING;                        // 上电完成
    if (i == 2) { status.state = NW_STA_OFF; CHECK(wifi_system_check() && event_count == 1 && !radio()); }
  }
  // 系统自己关闭的不是失败
  CHECK(ask(1, 19, off, 24) == 0);
  event_count = 0; CHECK(!wifi_system_check() && event_count == 0);
  CHECK(ask(1, 19, on, 24) == 0); status.state = NW_STA_IDLE;
  CHECK(!unlocked && !held);
  event_count = 0;
}

// 连续加入同名的网络。组件按 nw_mainline.c 的次序模仿：接受请求时开始计时，工作线程稍后取走，再由连接过程处理；
// 每次决定和送出消息之间，系统都可能提出新的请求。每个没有被取代的请求正好得到一个结果，而且是它自己的
enum { NOTHING, JOIN, LEAVE };
static struct {
  int queued, sent, busy, waiting, precise;                            // 等待取走的请求；已经取走、连接过程还没有收到；正在处理；在计时；下一步有更确切的原因
  int honest;                                                          // 组件接受请求时就改变状态。为 0 时一直显示空闲，只能靠编号
  unsigned clock, limit, latest, about, expected, same;                // latest 是系统最近的请求，0 表示没有；about 是组件正在说的
  unsigned results;                                                    // latest 得到了几个结果
} model;
static void reported(void) { if (model.latest) { CHECK(model.about == model.latest); model.results++; } }
static void system_acts(unsigned odds) {
  static unsigned requests;
  static uint32_t off[6] = {1, 1, 0}, on[6] = {1, 1, 1};
  uint8_t wanted[856] = {0};
  if ((unsigned)rand() % odds) return;
  event_count = 0;
  const int kind = rand() % 8;
  model.waiting = 0; model.results = 0; model.latest = 0;
  if (kind == 0) { CHECK(!ask(1, 22, NULL, 0)); model.queued = LEAVE; return; }
  if (kind == 1) { CHECK(!ask(1, 19, off, 24) && !ask(1, 19, on, 24)); model.queued = NOTHING; model.busy = model.sent = 0; status.state = NW_STA_IDLE; return; }
  wanted[6] = 1; wanted[0xc] = 4; memcpy(wanted + 0x10, "Home", 4);
  CHECK(!ask(1, 20, wanted, 856));
  // 内容相同的请求，组件分不出是不是正在取走的那个，会当成同一个
  model.same = rand() & 1;
  model.queued = JOIN; model.waiting = 1; model.limit = model.clock + 30; model.latest = ++requests;
  status.state = model.honest ? NW_STA_AUTH : NW_STA_IDLE;
}
static void component_says(int result, unsigned state) {
  static const uint8_t meanings[] = {[NW_RES_OK] = 1, [NW_RES_NOT_FOUND] = 2, [NW_RES_TIMEOUT] = 9, [NW_RES_REJECTED] = 5, [NW_RES_BAD_KEY] = 21};
  if (model.queued) return;                                            // 有新的请求在排队，以前的消息都不送
  status.state = state; model.waiting = 0; model.about = model.latest; model.expected = meanings[result];
  system_acts(6);
  wifi_system_joined(result);
}
static void component_step(unsigned odds) {
  model.clock += (unsigned)rand() % 8;
  if (model.sent) { model.sent = 0; model.busy = 1; wifi_system_began(); }
  system_acts(odds);
  if (model.busy && model.precise) { model.precise = 0; model.busy = 0; component_says(NW_RES_BAD_KEY, NW_STA_IDLE); }
  else if (model.busy && rand() % 4 == 0) {
    static const int failures[] = {NW_RES_NOT_FOUND, NW_RES_TIMEOUT, NW_RES_REJECTED, NW_RES_REJECTED};
    const int way = rand() % 6;
    model.precise = way == 3; model.busy = model.precise;
    if (way < 4) component_says(failures[way], NW_STA_IDLE); else component_says(NW_RES_OK, NW_STA_UP);
  }
  system_acts(odds);
  wifi_system_timing(1);
  system_acts(odds);
  if (model.waiting && model.clock >= model.limit) {
    const unsigned about = model.latest;
    model.waiting = model.busy = 0; model.queued = LEAVE; status.state = NW_STA_IDLE;
    model.about = about; model.expected = 9;
    system_acts(2);
    wifi_system_joined(NW_RES_TIMEOUT);
  }
  if (model.queued && rand() % 3) {
    const int taken = model.queued;
    const unsigned before = model.latest;
    system_acts(odds);
    model.sent = taken == JOIN; model.busy = model.precise = 0;
    if (model.queued == taken && (model.latest == before || model.same)) { model.queued = NOTHING; if (taken == JOIN) status.state = NW_STA_AUTH; }
  }
  wifi_system_timing(0);
  if (!model.queued && !model.sent && !model.precise) wifi_system_check();
  event_count = 0;
}
static void switching(void) {
  for (int run = 0; run < 20000 && failures < 20; run++) {
    memset(&model, 0, sizeof(model)); model.honest = run & 1; status.state = NW_STA_IDLE;
    system_acts(1);
    for (int i = 0; i < 40; i++) component_step(12);
    for (int i = 0; i < 40; i++) component_step(1000000000);
    CHECK(model.results == (model.latest != 0));
    if (model.latest) CHECK(result_now() == model.expected);
    CHECK(ask(1, 22, NULL, 0) == 0);
    event_count = 0;
  }
  memset(&model, 0, sizeof(model)); status.state = NW_STA_IDLE;
}

static void one_network(void) {
  uint8_t join[856] = {0};
  const int before = joins;
  found = 2;
  wifi_system_scanned();
  wifi_system_only("Home");
  CHECK(ask(0, 11, NULL, 1228) == 0 && box[0x60] == 4 && ask(0, 11, NULL, 1228) == 5);
  join[6] = 1; join[0xc] = 4; memcpy(join + 0x10, "Hom2", 4);
  CHECK(ask(1, 20, join, 856) == 22 && joins == before);
  join[0x13] = 'e'; CHECK(ask(1, 20, join, 856) == 0 && joins == before + 1);
  join[0xc] = 3; CHECK(ask(1, 20, join, 856) == 22 && joins == before + 1);
  wifi_system_only("");
  wifi_system_scanned();
  CHECK(ask(0, 11, NULL, 1228) == 0 && ask(0, 11, NULL, 1228) == 0 && ask(0, 11, NULL, 1228) == 5);
  event_count = 0;
}

static void other(void) {
  uint32_t off[6] = {1, 1, 0}, on[6] = {1, 1, 1, 1, 1, 1};
  uint8_t scan[5520] = {0};
  CHECK(ask(0, 19, NULL, 24) == 0 && word(box, 4) == 1 && word(box, 8) == 1);
  CHECK(ask(1, 19, on, 24) == 0 && event_count == 0);                 // 没有变化
  CHECK(ask(1, 19, off, 24) == 0 && !power && event_count == 1 && events[0].code == 1);
  CHECK(ask(0, 19, NULL, 24) == 0 && word(box, 8) == 0);
  CHECK(ask(1, 10, scan, 5520) == 50 && ask(0, 11, NULL, 1228) == 50);
  CHECK(ask(1, 19, on, 24) == 0 && power && event_count == 2);
  CHECK(ask(0, 27, NULL, 4824) == 0 && word(box, 4) == 5);            // 6 GHz 的频道不列出
  CHECK(word(box, 0xc) == 1 && word(box, 0x10) == 0x8a && word(box, 0x18) == 14 && word(box, 0x1c) == 0xa && word(box, 0x24) == 36 && word(box, 0x28) == 0x92);
  CHECK(ask(0, 12, NULL, 16) == 0 && ask(0, 12, NULL, 15) == 22 && ask(0, 27, NULL, 100) == 22);
  CHECK(ask(0, 43, NULL, 256) == 0 && !strcmp((char *)box, "ath11k"));
  CHECK(ask(0, 400, NULL, 8) == 102 && ask(1, 400, NULL, 8) == 102);
  // 任意类型和长度都不能越界
  for (int i = 0; i < 200000; i++) {
    uint8_t noise[6000]; const uint32_t length = (uint32_t)rand() % (i % 7 ? 128 : 6000);
    for (uint32_t at = 0; at < length; at++) noise[at] = (uint8_t)rand();
    event_count = 0;
    ask(rand() & 1, (uint32_t)rand() % 400, noise, length);
    CHECK(request.length <= length);
  }
}

int main(void) {
  networks(); scanning(); joining(); order(); switching(); one_network(); other(); channel_table();
  free(box);
  printf("wifi_system_test：%d 项检查，%d 项失败\n", checks, failures);
  return failures != 0;
}
