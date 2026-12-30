// WifiInterface.cpp 和 WifiSystem.c 一起：没有锁时不接网卡的消息；网卡的消息晚到时，en0 的状态仍然是对的
#include "interface_fakes.h"
#include "WifiInterface.h"
#include "WifiSystem.h"

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("wifi_interface_test.cpp:%d %s\n", __LINE__, #x); } } while (0)

bool noMemory;
struct ifnet en0;
static struct nw_wifi_status status;
static struct nw_wifi_events events;
extern "C" {
int nw_wifi_scan(const uint8_t *, size_t) { return 0; }
int nw_wifi_bss_get(int, struct nw_bss_info *) { return -2; }
int nw_wifi_connect(const uint8_t *, size_t, const uint8_t *, const char *, size_t) { status.state = NW_STA_AUTH; return 0; }
void nw_wifi_disconnect(void) { status.state = NW_STA_IDLE; }
void nw_wifi_power(int on) { status.state = on ? NW_STA_IDLE : NW_STA_OFF; }
void nw_wifi_status_get(struct nw_wifi_status *out) { *out = status; }
int nw_wifi_tx_packet(void *, size_t, int (*)(void *, size_t, void *, size_t), void (*)(void *)) { return 0; }
int wifi_system_channel(int, struct wifi_channel *) { return -1; }
int wifi_system_country(uint8_t *) { return -1; }
void wifi_card_address(const uint8_t *) {}
void gts7l_wifi_wake(void) {}
errno_t ether_demux(ifnet_t, mbuf_t, char *, protocol_family_t *) { return 0; }
errno_t ether_add_proto(ifnet_t, protocol_family_t, const struct ifnet_demux_desc *, u_int32_t) { return 0; }
errno_t ether_del_proto(ifnet_t, protocol_family_t) { return 0; }
errno_t ether_check_multi(ifnet_t, const struct sockaddr *) { return 0; }
errno_t ether_frameout_extended(ifnet_t, mbuf_t *, const struct sockaddr *, const char *, const char *, u_int32_t *, u_int32_t *) { return 0; }
}

static bool up() { return en0.flags & IFF_RUNNING; }
static int ask(uint32_t type, const uint8_t *bytes, uint32_t length) {
  static uint8_t copy[1024];
  memcpy(copy, bytes, length);
  struct wifi_request request = {type, 0, length, copy};
  return wifi_system_set(&request);
}
static void join(void) {
  uint8_t wanted[856] = {};
  wanted[6] = 1; wanted[0xc] = 4; memcpy(wanted + 0x10, "Home", 4);
  CHECK(!ask(20, wanted, sizeof(wanted)));
}

int main() {
  noMemory = true;
  CHECK(!wifi::handlers(&events) && !events.connect_done && !events.link_lost && !events.rx_packet);
  noMemory = false;
  CHECK(wifi::handlers(&events) && events.connect_done && events.link_lost);
  const uint8_t address[6] = {2, 1, 2, 3, 4, 5};
  wifi::publish(address);
  status.state = NW_STA_IDLE;

  join(); wifi_system_began();
  status.state = NW_STA_UP; events.connect_done(NW_RES_OK);
  CHECK(up());
  // 换到另一个网络：接受请求时就断开；新的连上以后，前一个的断开才到
  join();
  CHECK(!up());
  events.link_lost(8); events.connect_done(NW_RES_REJECTED);
  wifi_system_began();
  status.state = NW_STA_UP; events.connect_done(NW_RES_OK);
  CHECK(up());
  events.link_lost(8);
  CHECK(up());
  // 真的断开
  status.state = NW_STA_IDLE; events.link_lost(3);
  CHECK(!up());
  // 关闭以后才到的成功
  join(); wifi_system_began(); status.state = NW_STA_UP;
  const uint32_t off[6] = {1, 1, 0};
  CHECK(!ask(19, reinterpret_cast<const uint8_t *>(off), sizeof(off)));
  status.state = NW_STA_UP; events.connect_done(NW_RES_OK);
  CHECK(!up());
  printf("wifi_interface_test：%d 项检查，%d 项失败\n", checks, failures);
  return failures != 0;
}
