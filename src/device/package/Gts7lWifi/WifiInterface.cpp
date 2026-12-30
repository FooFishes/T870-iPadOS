// SPDX-License-Identifier: MIT
// iPadOS 看到的网卡：BSD 的网络接口 en0、IOKit 里描述它的服务，以及 Wi-Fi 专用的请求和事件。
// 系统先试着打开 IO80211 的 IOKit 连接，打不开时改用 en0 上的 ioctl。这里只提供后一种，内容由 WifiSystem.c 处理
#include "NetworkClasses.h"
#include <libkern/c++/OSUnserialize.h>
extern "C" {                                                           // 这些头文件自己没有区分 C 和 C++
#include <net/bpf.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <net/if_dl.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <sys/kauth.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/proc.h>
#include <sys/sockio.h>
#include <sys/systm.h>
}
#include "WifiInterface.h"
#include "WifiSystem.h"

#define LOG(format, ...) IOLog("Gts7lWifi: " format "\n", ##__VA_ARGS__)

extern "C" errno_t ether_demux(ifnet_t interface, mbuf_t packet, char *header, protocol_family_t *family);
extern "C" errno_t ether_add_proto(ifnet_t interface, protocol_family_t family, const struct ifnet_demux_desc *list, u_int32_t count);
extern "C" errno_t ether_del_proto(ifnet_t interface, protocol_family_t family);
extern "C" errno_t ether_check_multi(ifnet_t interface, const struct sockaddr *address);
extern "C" errno_t ether_frameout_extended(ifnet_t interface, mbuf_t *packet, const struct sockaddr *target, const char *address, const char *type,
                                           u_int32_t *before, u_int32_t *after);

class IO80211Controller : public IOEthernetController { OSDeclareDefaultStructors(IO80211Controller) };
class IO80211Interface : public IOEthernetInterface { OSDeclareDefaultStructors(IO80211Interface) };
OSDefineMetaClassAndStructors(IO80211Controller, IOEthernetController)
OSDefineMetaClassAndStructors(IO80211Interface, IOEthernetInterface)

namespace {
constexpr unsigned headerBytes = 14, addressBytes = 6, payloadBytes = 1500;
constexpr unsigned long setRequest = 0x802869c8, getRequest = 0xc02869c9;
struct Request { char name[16]; uint32_t type, value, length, unused; user_addr_t data; };
static_assert(sizeof(Request) == 40);

ifnet_t card;
uint8_t hardwareAddress[addressBytes], currentAddress[addressBytes];
bool linked;
IOLock *stateLock;                                                     // 见 WifiSystem.c。请求和网卡的线程都会等它，拿着它时不能等网卡

// ---- 数据 ----

int readPacket(void *context, size_t offset, void *to, size_t length) { return mbuf_copydata(static_cast<mbuf_t>(context), offset, length, to); }
void freePacket(void *context) { mbuf_freem(static_cast<mbuf_t>(context)); }

errno_t send(ifnet_t, mbuf_t packet) {
  bpf_tap_out(card, DLT_EN10MB, packet, nullptr, 0);
  const size_t length = mbuf_pkthdr_len(packet);
  if (!linked || length < headerBytes || length > headerBytes + payloadBytes || nw_wifi_tx_packet(packet, length, readPacket, freePacket)) {
    ifnet_stat_increment_out(card, 0, 0, 1);
    mbuf_freem(packet);
    return 0;
  }
  ifnet_stat_increment_out(card, 1, static_cast<uint32_t>(length), 0);
  gts7l_wifi_wake();
  return 0;
}

mbuf_t firstReceived, lastReceived;
struct ifnet_stat_increment_param received;

// 收到的帧先串起来，一批结束时一起交给系统
void receive(void *context, size_t length, nw_packet_reader reader) {
  constexpr size_t shift = 2;                                         // 使 IP 头对齐到 4 字节
  mbuf_t packet = nullptr;
  unsigned pieces = 1;
  if (!card || length <= headerBytes || length > headerBytes + payloadBytes) return;
  if (mbuf_allocpacket(MBUF_DONTWAIT, length + shift, &pieces, &packet)) { received.errors_in++; return; }
  auto *header = static_cast<uint8_t *>(mbuf_data(packet)) + shift;
  if (reader(context, 0, header, length) || mbuf_setdata(packet, header + headerBytes, length - headerBytes)) {
    mbuf_freem(packet);
    received.errors_in++;
    return;
  }
  mbuf_pkthdr_setlen(packet, length - headerBytes);
  mbuf_pkthdr_setrcvif(packet, card);
  mbuf_pkthdr_setheader(packet, header);
  bpf_tap_in(card, DLT_EN10MB, packet, header, headerBytes);
  if (lastReceived) mbuf_setnextpkt(lastReceived, packet); else firstReceived = packet;
  lastReceived = packet;
  received.packets_in++; received.bytes_in += static_cast<uint32_t>(length);
}
void deliver() {
  if (!firstReceived) return;
  mbuf_t packets = firstReceived;
  const struct ifnet_stat_increment_param counts = received;
  firstReceived = lastReceived = nullptr;
  received = {};
  ifnet_input(card, packets, &counts);
}

// ---- 请求 ----

void media(uint32_t *current, uint32_t *status, uint32_t *active) {
  *current = IFM_IEEE80211 | IFM_AUTO;
  *active = *current;
  *status = IFM_AVALID | (linked ? IFM_ACTIVE : 0);
}

// 日志里只写编号和长度。请求里有密码和网络名称，不能写。失败的请求每种只记三次
void note(bool set, const Request &request, int error) {
  static uint8_t seen[2][512];
  uint8_t &times = seen[set][min(request.type, 511)];
  if (times >= 3) return;
  times++;
  char name[32] = "";
  proc_selfname(name, sizeof(name));
  LOG("%s: %s %u, %u bytes: %d", name, set ? "set" : "get", request.type, request.length, error);
}

errno_t control(bool set, Request *request) {
  uint8_t *data = nullptr;
  const uint32_t capacity = request->data ? request->length : 0;
  // 更大的请求都是这里没有的功能
  if (capacity > WIFI_REQUEST_BYTES) { note(set, *request, EOPNOTSUPP); return EOPNOTSUPP; }
  // 能加入网络和改变网卡状态的只有系统服务
  if (set && !kauth_cred_issuser(kauth_cred_get())) { note(set, *request, EPERM); return EPERM; }
  errno_t error = 0;
  if (capacity) {
    data = static_cast<uint8_t *>(IOMallocZeroData(capacity));
    if (!data) return ENOMEM;
    error = copyin(request->data, data, capacity);
  }
  struct wifi_request plain = {request->type, request->value, capacity, data};
  if (!error) error = set ? wifi_system_set(&plain) : wifi_system_get(&plain);
  note(set, *request, error);
  if (set && request->type == WIFI_SET_JOIN && data) {
    char kind[96];
    wifi_system_describe_join(&plain, kind, sizeof(kind));
    LOG("join request: %s: %d", kind, error);
  }
  if (!error && !set) {
    request->value = plain.value;
    request->length = min(plain.length, capacity);
    if (request->length) error = copyout(data, request->data, request->length);
  }
  if (data) { memset_s(data, capacity, 0, capacity); IOFreeData(data, capacity); }
  if (set) gts7l_wifi_wake();
  return error;
}

errno_t configure(ifnet_t, unsigned long command, void *data) {
  switch (command) {
  case getRequest: return control(false, static_cast<Request *>(data));
  case setRequest: return control(true, static_cast<Request *>(data));
  case SIOCGIFMEDIA64: {
    auto *answer = static_cast<struct ifmediareq64 *>(data);
    uint32_t current, status, active;
    media(&current, &status, &active);
    const user_addr_t list = CAST_USER_ADDR_T(answer->ifmu_ulist);
    const int room = answer->ifm_count;
    answer->ifm_current = static_cast<int>(current); answer->ifm_mask = 0; answer->ifm_status = static_cast<int>(status); answer->ifm_active = static_cast<int>(active);
    answer->ifm_count = 1;
    return list && room >= 1 ? copyout(&current, list, sizeof(current)) : 0;
  }
  case SIOCSIFFLAGS: case SIOCADDMULTI: case SIOCDELMULTI: return 0;
  case SIOCSIFMTU: {
    const int bytes = static_cast<struct ifreq *>(data)->ifr_mtu;
    return bytes >= 576 && bytes <= static_cast<int>(payloadBytes) ? ifnet_set_mtu(card, static_cast<uint32_t>(bytes)) : EINVAL;
  }
  }
  return EOPNOTSUPP;
}

// ---- 建立接口 ----

errno_t createInterface() {
  static const uint8_t broadcast[addressBytes] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  struct ifnet_init_eparams wanted = {};
  wanted.ver = IFNET_INIT_CURRENT_VERSION; wanted.len = sizeof(wanted); wanted.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
  wanted.uniqueid = hardwareAddress; wanted.uniqueid_len = sizeof(hardwareAddress);
  wanted.name = "en"; wanted.unit = 0; wanted.family = IFNET_FAMILY_ETHERNET; wanted.subfamily = IFNET_SUBFAMILY_WIFI; wanted.type = IFT_ETHER;
  wanted.output = send; wanted.ioctl = configure;
  wanted.demux = ether_demux; wanted.add_proto = ether_add_proto; wanted.del_proto = ether_del_proto; wanted.check_multi = ether_check_multi;
  wanted.framer_extended = ether_frameout_extended;
  wanted.broadcast_addr = broadcast; wanted.broadcast_len = sizeof(broadcast);
  ifnet_t made = nullptr;
  if (const errno_t error = ifnet_allocate_extended(&wanted, &made)) return error;
  ifnet_set_mtu(made, payloadBytes);
  ifnet_set_addrlen(made, addressBytes);
  ifnet_set_hdrlen(made, headerBytes);
  ifnet_set_flags(made, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff);
  struct { struct sockaddr_dl address; } link = {};
  link.address.sdl_len = sizeof(link); link.address.sdl_family = AF_LINK; link.address.sdl_type = IFT_ETHER; link.address.sdl_alen = addressBytes;
  memcpy(LLADDR(&link.address), hardwareAddress, addressBytes);
  if (const errno_t error = ifnet_attach(made, &link.address)) { ifnet_release(made); return error; }
  bpfattach(made, DLT_EN10MB, headerBytes);
  card = made;
  return 0;
}

template <typename Service> Service *attachTo(IOService *provider, const char *name) {
  auto *service = new Service;
  if (service && service->init() && service->attach(provider)) { service->setName(name); return service; }
  OSSafeReleaseNULL(service);
  return nullptr;
}

void setData(IOService *service, const char *key, const void *bytes, unsigned length) {
  OSData *data = OSData::withBytes(bytes, length);
  if (data) service->setProperty(key, data);
  OSSafeReleaseNULL(data);
}

void publishServices(void *, wait_result_t) {
  const errno_t error = createInterface();
  if (error) return LOG("en0 was not created: %d", error);
  // 设备树里的 wlan 节点，wifid 也按这个名字找网卡
  OSDictionary *matching = IOService::nameMatching("wlan");
  IOService *provider = matching ? IOService::waitForMatchingService(matching, 5ull * NSEC_PER_SEC) : nullptr;
  OSSafeReleaseNULL(matching);
  LOG("en0 created, device tree node %s", provider ? "found" : "missing");
  IO80211Controller *controller = attachTo<IO80211Controller>(provider ? provider : IOService::getResourceService(), "IO80211Controller");
  OSSafeReleaseNULL(provider);
  IO80211Interface *interface = controller ? attachTo<IO80211Interface>(controller, "en0") : nullptr;
  if (!interface) return LOG("the Wi-Fi services were not created");
  setData(controller, "IOMACAddress", hardwareAddress, addressBytes);
  controller->setProperty("IOModel", "QCA6390");
  controller->setProperty("IOVendor", "Qualcomm");
  controller->setProperty("IOFeatures", 0ull, 32);
  interface->setProperty("IOInterfaceName", "en0");
  interface->setProperty("BSD Name", "en0");
  interface->setProperty("IOInterfaceNamePrefix", "en");
  interface->setProperty("IOInterfaceUnit", 0ull, 32);
  interface->setProperty("IOInterfaceType", static_cast<unsigned long long>(IFT_ETHER), 8);
  interface->setProperty("IOInterfaceState", 0ull, 32);
  interface->setProperty("IOMaxTransferUnit", static_cast<unsigned long long>(payloadBytes), 32);
  interface->setProperty("IOMediaAddressLength", static_cast<unsigned long long>(addressBytes), 8);
  interface->setProperty("IOMediaHeaderLength", static_cast<unsigned long long>(headerBytes), 8);
  interface->setProperty("IOBuiltin", true);
  interface->setProperty("IOPrimaryInterface", true);
  interface->setProperty("IO80211InterfaceRole", "Infrastructure");
  controller->registerService();
  interface->registerService();
}

void announceLink(bool up) {
  // 消息头之后依次是类别、编号和名字
  struct Target { uint32_t family, unit; char name[IFNAMSIZ]; };
  alignas(struct kern_event_msg) uint8_t bytes[KEV_MSG_HEADER_SIZE + sizeof(Target)] = {};
  auto *event = reinterpret_cast<struct kern_event_msg *>(bytes);
  event->total_size = sizeof(bytes); event->vendor_code = KEV_VENDOR_APPLE; event->kev_class = KEV_NETWORK_CLASS;
  event->kev_subclass = KEV_DL_SUBCLASS; event->event_code = up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF;
  const Target target = {ifnet_family(card), ifnet_unit(card), "en"};
  memcpy(bytes + KEV_MSG_HEADER_SIZE, &target, sizeof(target));
  ifnet_event(card, event);
}

void joined(int result) { LOG("join finished: %d", result); wifi_system_joined(result); }
void lost(int reason) { LOG("connection lost: %d", reason); wifi_system_lost(reason); }
}  // namespace

extern "C" void wifi_system_event(uint32_t code, const void *data, size_t length) {
  if (!card) return;
  char name[16] = "en0";
  struct kev_msg event = {};
  event.vendor_code = KEV_VENDOR_APPLE; event.kev_class = KEV_IEEE80211_CLASS; event.kev_subclass = 1; event.event_code = code;
  event.dv[0].data_length = sizeof(name); event.dv[0].data_ptr = name;
  event.dv[1].data_length = static_cast<uint32_t>(length); event.dv[1].data_ptr = const_cast<void *>(data);
  kev_post_msg(&event);
}

extern "C" void wifi_system_lock(void) { IOLockLock(stateLock); }
extern "C" void wifi_system_unlock(void) { IOLockUnlock(stateLock); }

extern "C" void wifi_system_address(const uint8_t *address) { wifi_card_address(address ? address : hardwareAddress); }

extern "C" void wifi_system_address_changed(const uint8_t *address) {
  if (!address) address = hardwareAddress;
  if (card && memcmp(currentAddress, address, addressBytes)) {
    memcpy(currentAddress, address, addressBytes);
    LOG("%s address: %d", address == hardwareAddress ? "own" : "private", ifnet_set_lladdr(card, address, addressBytes));
  }
}

extern "C" void wifi_system_link(int up) {
  if (!card || linked == !!up) return;
  linked = up;
  ifnet_set_flags(card, up ? IFF_RUNNING : 0, IFF_RUNNING);
  announceLink(up);
}

bool wifi::handlers(struct nw_wifi_events *events) {
  if (!(stateLock = IOLockAlloc())) return false;
  events->scan_done = wifi_system_scanned; events->connect_done = joined; events->link_lost = lost;
  events->rx_packet = receive; events->rx_flush = deliver;
  return true;
}

void wifi::publish(const uint8_t *address) {
  memcpy(hardwareAddress, address, addressBytes);
  memcpy(currentAddress, address, addressBytes);
  thread_t thread;
  if (kernel_thread_start(publishServices, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
