// 让 WifiInterface.cpp 在电脑上运行：它用到的内核函数和类都由这里代替，只有锁和网络接口的状态是真的记下来的
#pragma once
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int errno_t, wait_result_t, thread_t, protocol_family_t;
typedef unsigned u_int32_t;
typedef uint64_t user_addr_t;
template <class... A> void IOLog(const char *format, A... a) { if (getenv("SHOW")) printf(format, a...); }
inline size_t min(size_t a, size_t b) { return a < b ? a : b; }
constexpr int KERN_SUCCESS = 0;
constexpr unsigned long long NSEC_PER_SEC = 1000000000;
inline int kernel_thread_start(void (*body)(void *, wait_result_t), void *, thread_t *) { body(nullptr, 0); return KERN_SUCCESS; }
inline void thread_deallocate(thread_t) {}

struct IOLock { bool held; };
extern bool noMemory;
inline IOLock *IOLockAlloc() { return noMemory ? nullptr : new IOLock(); }
inline void IOLockLock(IOLock *l) { if (l->held) abort(); l->held = true; }
inline void IOLockUnlock(IOLock *l) { if (!l->held) abort(); l->held = false; }

// ---- 网络接口 ----

struct ifnet { unsigned flags; };
typedef struct ifnet *ifnet_t;
typedef struct mbuf *mbuf_t;
struct sockaddr { int unused; };
struct sockaddr_dl { uint8_t sdl_len, sdl_family, sdl_type, sdl_alen, data[8]; };
#define LLADDR(address) ((address)->data)
struct ifnet_demux_desc {};
struct ifnet_stat_increment_param { uint32_t packets_in, bytes_in, errors_in; };
struct ifmediareq64 { int ifm_count, ifm_current, ifm_mask, ifm_status, ifm_active; user_addr_t ifmu_ulist; };
struct ifreq { int ifr_mtu; };
struct ifnet_init_eparams {
  uint32_t ver, len, flags; const void *uniqueid; uint32_t uniqueid_len; const char *name; uint32_t unit, family, subfamily, type;
  errno_t (*output)(ifnet_t, mbuf_t); errno_t (*ioctl)(ifnet_t, unsigned long, void *);
  errno_t (*demux)(ifnet_t, mbuf_t, char *, protocol_family_t *);
  errno_t (*add_proto)(ifnet_t, protocol_family_t, const struct ifnet_demux_desc *, u_int32_t);
  errno_t (*del_proto)(ifnet_t, protocol_family_t);
  errno_t (*check_multi)(ifnet_t, const struct sockaddr *);
  errno_t (*framer_extended)(ifnet_t, mbuf_t *, const struct sockaddr *, const char *, const char *, u_int32_t *, u_int32_t *);
  const void *broadcast_addr; uint32_t broadcast_len;
};
enum { DLT_EN10MB, AF_LINK, IFNET_INIT_CURRENT_VERSION, IFNET_INIT_LEGACY, IFNET_INIT_NX_NOAUTO, IFNET_FAMILY_ETHERNET, IFNET_SUBFAMILY_WIFI, IFT_ETHER, IFM_IEEE80211, IFM_AUTO,
       IFM_AVALID, IFM_ACTIVE, KEV_VENDOR_APPLE, KEV_NETWORK_CLASS, KEV_DL_SUBCLASS, KEV_DL_LINK_ON, KEV_DL_LINK_OFF, KEV_IEEE80211_CLASS, IFNAMSIZ = 16, KEV_MSG_HEADER_SIZE = 24, MBUF_DONTWAIT };
enum { IFF_BROADCAST = 2, IFF_RUNNING = 0x40, IFF_SIMPLEX = 0x800, IFF_MULTICAST = 0x8000 };
enum : unsigned long { SIOCGIFMEDIA64 = 1, SIOCSIFFLAGS, SIOCADDMULTI, SIOCDELMULTI, SIOCSIFMTU };
#define CAST_USER_ADDR_T(x) (x)
struct kern_event_msg { uint32_t total_size, vendor_code, kev_class, kev_subclass, id, event_code; };
struct kev_msg { uint32_t vendor_code, kev_class, kev_subclass, event_code; struct { uint32_t data_length; void *data_ptr; } dv[5]; };
extern struct ifnet en0;
inline errno_t ifnet_allocate_extended(ifnet_init_eparams *, ifnet_t *out) { *out = &en0; return 0; }
inline errno_t ifnet_set_flags(ifnet_t i, unsigned flags, unsigned mask) { i->flags = (i->flags & ~mask) | (flags & mask); return 0; }
inline errno_t ifnet_attach(ifnet_t, const sockaddr_dl *) { return 0; }
template <class... A> int ifnet_set_mtu(A...) { return 0; }
template <class... A> int ifnet_set_addrlen(A...) { return 0; }
template <class... A> int ifnet_set_hdrlen(A...) { return 0; }
template <class... A> int ifnet_set_lladdr(A...) { return 0; }
template <class... A> int ifnet_event(A...) { return 0; }
template <class... A> int ifnet_input(A...) { return 0; }
template <class... A> uint32_t ifnet_family(A...) { return 0; }
template <class... A> uint32_t ifnet_unit(A...) { return 0; }
template <class... A> void ifnet_release(A...) {}
template <class... A> void ifnet_stat_increment_out(A...) {}
template <class... A> void bpfattach(A...) {}
template <class... A> void bpf_tap_in(A...) {}
template <class... A> void bpf_tap_out(A...) {}
template <class... A> int kev_post_msg(A...) { return 0; }
template <class... A> int mbuf_copydata(A...) { return 0; }
template <class... A> int mbuf_allocpacket(A...) { return 1; }
template <class... A> int mbuf_setdata(A...) { return 0; }
template <class... A> void *mbuf_data(A...) { return nullptr; }
template <class... A> size_t mbuf_pkthdr_len(A...) { return 0; }
template <class... A> void mbuf_freem(A...) {}
template <class... A> void mbuf_setnextpkt(A...) {}
template <class... A> void mbuf_pkthdr_setlen(A...) {}
template <class... A> void mbuf_pkthdr_setrcvif(A...) {}
template <class... A> void mbuf_pkthdr_setheader(A...) {}

// ---- 请求 ----

inline void proc_selfname(char *name, int) { *name = 0; }
inline int kauth_cred_get() { return 0; }
inline bool kauth_cred_issuser(int) { return true; }
inline int copyin(user_addr_t, void *, size_t) { return 0; }
inline int copyout(const void *, user_addr_t, size_t) { return 0; }
inline void *IOMallocZeroData(size_t n) { return calloc(1, n); }
inline void IOFreeData(void *p, size_t) { free(p); }
inline int memset_s(void *p, size_t, int c, size_t n) { memset(p, c, n); return 0; }

// ---- IOKit ----

struct OSObject { void release() {} };
struct OSDictionary : OSObject {};
struct OSData : OSObject { static OSData *withBytes(const void *, unsigned) { return nullptr; } };
struct IOService : OSObject {
  virtual ~IOService() = default;
  bool init() { return true; }
  bool attach(IOService *) { return true; }
  void setName(const char *) {}
  void registerService() {}
  template <class... A> void setProperty(A...) {}
  static OSDictionary *nameMatching(const char *) { return nullptr; }
  static IOService *waitForMatchingService(OSDictionary *, uint64_t) { return nullptr; }
  static IOService *getResourceService() { return nullptr; }
};
struct IOEthernetController : IOService {};
struct IOEthernetInterface : IOService {};
#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, parent)
#define OSSafeReleaseNULL(p) do { (p) = nullptr; } while (0)
