// 启动 cfg80211、mac80211、MHI 和 ath11k，并把它们的日志交给内核。接口见上游组件的 nw_abi.h。
// 上游组件里对应的 nw_wifi.c 和 nw_debug.c 是给 ath12k 写的，这里换成 ath11k 的
#include "lx_pci.h"
#include "lx_plat.h"
#include <net/mac80211.h>
#include "core.h"
#include "debug.h"
#include "pci.h"
#include "nw_board.h"
#include "nw_control_endpoint.h"
#include "nw_mainline.h"
#include "nw_qrtr.h"
#include "nw_wifi.h"
#include "WifiStation.h"
#include "WifiSystem.h"
#include <linux/mhi.h>

int mhi_init_hook(void);
int lx_init_cfg80211_init(void);
int lx_init_ieee80211_init(void);
int lx_init_ath11k_pci_init(void);
void lx_exit_cfg80211_exit(void);
void lx_exit_ieee80211_exit(void);
void lx_exit_ath11k_pci_exit(void);
extern const struct bus_type mhi_bus_type;

struct nw_wifi_stats nw_wifi_stats;
static struct ieee80211_hw *radio;
static unsigned started;                      // 已经启动的层数，停止时反过来

// ---- 日志 ----

static void line(int level, const char *format, va_list arguments) {
  char text[300];
  vsnprintf(text, sizeof(text), format, arguments);
  const size_t length = strlen(text);
  if (length && text[length - 1] == '\n') text[length - 1] = 0;
  lx_plat->log(level, text);
}
static struct ath11k_base *chip;
#define SAY(level) do { va_list arguments; va_start(arguments, format); line(level, format, arguments); va_end(arguments); } while (0)
void ath11k_info(struct ath11k_base *ab, const char *format, ...) { chip = ab; SAY(6); }
void ath11k_err(struct ath11k_base *ab, const char *format, ...) { chip = ab; SAY(3); }
void ath11k_warn(struct ath11k_base *ab, const char *format, ...) { chip = ab; SAY(4); }
void __ath11k_dbg(struct ath11k_base *ab, enum ath11k_debug_mask mask, const char *format, ...) { (void)ab; (void)mask; SAY(6); }
void ath11k_dbg_dump(struct ath11k_base *ab, enum ath11k_debug_mask mask, const char *message, const char *prefix, const void *bytes, size_t length) {
  (void)ab; (void)mask; (void)message; (void)prefix; (void)bytes; (void)length;
}

// 固件崩溃时会把自己的内存写进事先准备好的缓冲区。里面有崩溃原因的文字，挑出来写进日志
static int telling(const char *text) {
  static const char *const words[] = {"ssert", "ASSERT", "atal", "FATAL", "xception", "rror", "atchdog", ".c:", "crash", "CRASH"};
  for (unsigned i = 0; i < ARRAY_SIZE(words); i++)
    for (const char *at = text; *at; at++) if (!strncmp(at, words[i], strlen(words[i]))) return 1;
  return 0;
}
static void crash_report(void) {
  static int done;
  if (done || !chip || !ath11k_pci_priv(chip)->mhi_ctrl || ath11k_pci_priv(chip)->mhi_ctrl->ee != MHI_EE_RDDM) return;
  done = 1;
  struct mhi_controller *link = ath11k_pci_priv(chip)->mhi_ctrl;
  const int result = mhi_download_rddm_image(link, false);
  lx_log(4, "crash dump: %d, %u parts", result, link->rddm_image ? (unsigned)link->rddm_image->entries : 0);
  for (unsigned i = 0, lines = 0; link->rddm_image && i < link->rddm_image->entries; i++) {
    const char *bytes = link->rddm_image->mhi_buf[i].buf;
    char text[200];
    unsigned length = 0;
    for (size_t at = 0; bytes && at < link->rddm_image->mhi_buf[i].len && lines < 80; at++) {
      const char c = bytes[at];
      if (c >= 32 && c < 127 && length < sizeof(text) - 1) { text[length++] = c; continue; }
      text[length] = 0;
      if (length >= 12 && telling(text)) { lx_log(4, "crash dump %u+%zx: %s", i, at - length, text); lines++; }
      length = 0;
    }
  }
}

// ---- 和 WifiStation.c 之间的消息 ----

static uint64_t session;
static int copy_request(void *context, void *to, size_t length) { memcpy(to, context, length); return 0; }
static int station_request(const void *bytes, size_t length) {
  const int result = nw_wifi_control_receive(session, length, copy_request, (void *)bytes);
  if (result) lx_log(4, "station: request refused: %d", result);
  return result;
}
// 握手用的随机数必须来自系统，适配层自己的只是简单的数列
void read_random(void *bytes, unsigned length);
static void station_random(void *bytes, size_t length) { read_random(bytes, (unsigned)length); }
static int to_station(void *context, uint64_t to, const void *bytes, size_t length) {
  (void)context;
  if (to != session) return NW_CONTROL_SEND_CLOSED;
  station_receive(bytes, length);
  return NW_CONTROL_SEND_OK;
}
static void wake(void *context) { (void)context; }       // 双方在同一个线程上，不需要唤醒

static int open_channel(void) {
  static const struct nw_control_transport transport = {.send = to_station, .wake = wake};
  return nw_wifi_control_transport_set(&transport);
}
static int start_station(void) {
  static const struct station_port port = {.request = station_request, .random = station_random, .log = lx_log, .began = wifi_system_began, .chosen = wifi_system_chosen};
  const int result = nw_wifi_control_attach(&session);
  if (!result) station_start(&port, session);
  return result;
}

// ---- 网卡地址 ----

// 地址只能在接口关闭时更换。组件每次加入网络前都会关闭再打开接口，所以在打开之前更换。
// 设置和更换在不同的线程上，6 个字节合成一个数一次写完
static u64 wanted_address;
void wifi_card_address(const u8 *address) { __atomic_store_n(&wanted_address, ether_addr_to_u64(address), __ATOMIC_RELEASE); }
static int before_open(struct notifier_block *self, unsigned long event, void *data) {
  struct net_device *dev = netdev_notifier_info_to_dev(data);
  const u64 wanted = __atomic_load_n(&wanted_address, __ATOMIC_ACQUIRE);
  (void)self;
  if (event != NETDEV_PRE_UP || !wanted || ether_addr_to_u64(dev->dev_addr) == wanted) return NOTIFY_DONE;
  struct sockaddr address = {.sa_family = dev->type};
  u64_to_ether_addr(wanted, (u8 *)address.sa_data);
  const int result = dev->netdev_ops->ndo_set_mac_address(dev, &address);
  if (result) lx_log(4, "the address was not changed: %d", result);
  return NOTIFY_DONE;
}
static struct notifier_block open_notifier = {.notifier_call = before_open};
static int watch_card(void) { return register_netdevice_notifier(&open_notifier); }
static void unwatch_card(void) { unregister_netdevice_notifier(&open_notifier); }

// ---- 启动和运行 ----

static int start_transport(void) { return mhi_init_hook(); }
static const struct { const char *name; int (*start)(void); void (*stop)(void); } layers[] = {
  {"control channel", open_channel, NULL},
  {"interface", nw_mainline_init, NULL},
  {"cfg80211", lx_init_cfg80211_init, lx_exit_cfg80211_exit},
  {"station", start_station, NULL},
  {"address", watch_card, unwatch_card},
  {"mac80211", lx_init_ieee80211_init, lx_exit_ieee80211_exit},
  {"MHI", start_transport, NULL},
  {"QRTR", nw_qrtr_mhi_register, nw_qrtr_mhi_unregister},
  {"ath11k", lx_init_ath11k_pci_init, lx_exit_ath11k_pci_exit},
};

void nw_wifi_hw_ready(struct ieee80211_hw *hw) { radio = hw; }

// 频道表在网卡启动时建立，以后只有标志会随地区变化，所以其他线程也可以读
int wifi_system_channel(int index, struct wifi_channel *out) {
  for (int band = 0; radio && band < NUM_NL80211_BANDS; band++) {
    const struct ieee80211_supported_band *list = radio->wiphy->bands[band];
    for (int i = 0; list && i < list->n_channels; i++) {
      const struct ieee80211_channel *channel = &list->channels[i];
      if (channel->flags & IEEE80211_CHAN_DISABLED || index--) continue;
      *out = (struct wifi_channel){.mhz = (uint16_t)channel->center_freq, .passive = !!(channel->flags & (IEEE80211_CHAN_NO_IR | IEEE80211_CHAN_RADAR)),
        .radar = !!(channel->flags & IEEE80211_CHAN_RADAR), .wide40 = (channel->flags & IEEE80211_CHAN_NO_HT40) != IEEE80211_CHAN_NO_HT40,
        .wide80 = band != NL80211_BAND_2GHZ && !(channel->flags & IEEE80211_CHAN_NO_80MHZ)};
      return 0;
    }
  }
  return -1;
}

int wifi_system_country(uint8_t code[2]) {
  int known = 0;
  rcu_read_lock();
  const struct ieee80211_regdomain *region = radio ? get_wiphy_regdom(radio->wiphy) : NULL;
  if (region && region->alpha2[0] >= 'A' && region->alpha2[0] <= 'Z' && region->alpha2[1] >= 'A' && region->alpha2[1] <= 'Z') {
    code[0] = region->alpha2[0]; code[1] = region->alpha2[1];
    known = 1;
  }
  rcu_read_unlock();
  return known ? 0 : -1;
}
void nw_wifi_set_platform(const struct lx_platform *platform) { lx_plat = platform; }

int nw_wifi_start(const struct lx_platform *platform, const struct nw_board *board) {
  lx_plat = platform; nw_board = board;
  nw_wifi_buffer_pool_configure(1024 * 1024);
  lx_root_init(); nw_qrtr_init();
  for (; started < ARRAY_SIZE(layers); started++) {
    const int result = layers[started].start();
    if (!result) continue;
    lx_log(3, "%s did not start: %d", layers[started].name, result);
    nw_wifi_stats.last_err = result;
    nw_wifi_stop();
    return result;
  }
  if (nw_wifi_stats.stage < 2) nw_wifi_stats.stage = 2;   // 网络接口出现后由 nw_mainline.c 改成 4
  return 0;
}

void nw_wifi_stop(void) {
  nw_mainline_shutdown(); nw_wifi_control_shutdown();
  while (started) {
    started--;
    if (layers[started].start == start_transport) bus_unregister(&mhi_bus_type);
    else if (layers[started].stop) layers[started].stop();
  }
  radio = NULL;
  nw_wifi_buffer_pool_configure(0);
}

// 返回非零表示还有事情在进行，应当马上再调用
int nw_wifi_step(void) {
  static unsigned seen;
  nw_wifi_control_poll(); lx_pump();
  wifi_system_timing(1); nw_mainline_run(); wifi_system_timing(0);     // 加入请求的期限在 nw_mainline_run 里检查
  crash_report();
  const unsigned frames = nw_wifi_stats.frames;
  const int moved = frames != seen;
  seen = frames;
  return moved || nw_mainline_pending() || nw_wifi_control_pending() || !lx_next_wait_ms(1000);
}

void nw_wifi_poll(void) { nw_mainline_poll(); nw_wifi_control_poll(); }
void nw_wifi_irq_mode(int delivered) { lx_irq_polling(!delivered); }
void nw_wifi_irq_pending(uint32_t vectors) {
  for (; nw_board && vectors; vectors &= vectors - 1) lx_irq_raise(nw_board->irq_base + __builtin_ctz(vectors));
}
unsigned nw_wifi_wait_ms(unsigned most) { return nw_mainline_pending() || nw_wifi_control_pending() ? 0 : lx_next_wait_ms(most); }
