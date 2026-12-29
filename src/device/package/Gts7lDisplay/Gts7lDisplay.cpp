// SPDX-License-Identifier: MIT
// 显示和锁屏状态服务的本机部分。显示驱动是上游组件 GopFramebuffer（类 NativeLegacyDisplay），
// 锁屏状态服务是上游组件 AppleKeyStoreState（类 AppleKeyStore），这里负责创建它们，并实现它们要求主板提供的函数。
//
// 启动参数
//   gts7l-display=1   把引导程序点亮的帧缓冲作为显示器交给系统
//   gts7l-backlight   亮度调节，见 Backlight.cpp
//   aks=1             发布 AppleKeyStore
//   aks-sls=<n>       报告的锁屏状态，3 表示没有设置密码
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>

#define LOG(format, ...) IOLog("Gts7lDisplay: " format "\n", ##__VA_ARGS__)

extern "C" {
IOService *native_legacy_display_allocate(void);
IOService *native_keyevents_allocate(void);
bool native_aks_state_enabled(void);
void ramoops_release_screen(void);  // ramoops-console.patch
void gts7l_backlight_start(void);   // Backlight.cpp
int proc_selfpid(void);
void proc_selfname(char *buffer, int size);
}

namespace {
bool enabled(const char *argument) {
  uint32_t value = 0;
  return PE_parse_boot_argn(argument, &value, sizeof(value)) && value == 1;
}

// 只记录第 1、2、4、8…次，日志不会被刷屏
bool worthLogging(uint64_t count) { return (count & (count - 1)) == 0; }

uint64_t increment(volatile uint64_t *counter) { return __atomic_add_fetch(counter, 1, __ATOMIC_RELAXED); }

// 创建一个驱动对象并启动。失败时撤销，不留下半成品
bool launch(IOService *service, IOService *provider, const char *name) {
  if (!service || !service->init() || !service->attach(provider)) {
    LOG("%s: cannot create", name);
    OSSafeReleaseNULL(service);
    return false;
  }
  SInt32 score = 0;
  bool started = service->probe(provider, &score) && service->start(provider);
  if (!started) service->detach(provider);
  LOG("%s: %s", name, started ? "started" : "did not start");
  service->release();
  return started;
}

// 代表帧缓冲的设备节点。放在设备树的 /arm-io 下面，与苹果机型的 disp0 位置相同
IOService *publishFramebuffer(const PE_Video &video) {
  IOService *platform = IOService::getPlatform();
  IORegistryEntry *bus = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
  OSObject *memory = IODeviceMemory::withRange(video.v_baseAddr, video.v_rowBytes * video.v_height);
  OSArray *ranges = memory ? OSArray::withObjects(const_cast<const OSObject **>(&memory), 1) : nullptr;
  auto *nub = OSTypeAlloc(IOPlatformDevice);
  static const char type[] = "display-subsystem";
  OSData *kind = OSData::withBytes(type, sizeof(type));
  const uint32_t density = 274;  // 每英寸像素数，11 英寸 2560×1600。键盘的布局要用
  OSData *pitch = OSData::withBytes(&density, sizeof(density));
  bool ok = platform && bus && ranges && kind && pitch && nub && nub->init();
  if (ok) {
    nub->setName("gop-display");
    nub->setProperty("device_type", kind);
    nub->setProperty("dot-pitch", pitch);
    nub->setDeviceMemory(ranges);
    ok = nub->attach(platform) && nub->attachToParent(bus, gIODTPlane);
  }
  OSSafeReleaseNULL(pitch);
  OSSafeReleaseNULL(kind);
  OSSafeReleaseNULL(ranges);
  OSSafeReleaseNULL(memory);
  OSSafeReleaseNULL(bus);
  if (!ok) OSSafeReleaseNULL(nub);
  return nub;
}

void startDisplay() {
  PE_Video video = {};
  if (PE_current_console(&video) || !video.v_baseAddr || video.v_depth != 32 || video.v_rotate) {
    LOG("no usable framebuffer (depth %lu, rotate %u)", video.v_depth, video.v_rotate);
    return;
  }
  LOG("framebuffer %lx, %lux%lu, %lu bytes per row, display %lu", video.v_baseAddr, video.v_width, video.v_height,
      video.v_rowBytes, video.v_display);
  // 父类和画面缓冲都在预链接的模块里，要先启动它们
  static const char *const modules[] = {"com.apple.iokit.IOSurface", "com.apple.iokit.IOMobileGraphicsFamily"};
  for (const char *module : modules) {
    OSReturn status = OSKextLoadKextWithIdentifier(module);
    if (status != kOSReturnSuccess) { LOG("%s unavailable (%x)", module, status); return; }
  }
  OSDictionary *matching = IOService::serviceMatching("IOSurfaceRoot");
  IOService *surfaces = matching ? IOService::waitForMatchingService(matching, 10 * NSEC_PER_SEC) : nullptr;
  OSSafeReleaseNULL(matching);
  if (!surfaces) { LOG("IOSurfaceRoot did not appear"); return; }
  surfaces->release();
  if (IOService *nub = publishFramebuffer(video)) {
    launch(native_legacy_display_allocate(), nub, "display");
    nub->release();
  }
}

volatile uint64_t clients, swaps, rejected, transfers, failures, blanks, keyCalls, keyErrors;
volatile uint32_t screenTaken;
}  // namespace

extern "C" {
// 内核在显示类注册前后各有一个调用点（offline-component-load-probes.patch），我们只用 bsd_autoconf 里靠后的那个
void native_legacy_display_probe(void) {}

void native_legacy_display_late_probe(void) {
  if (native_aks_state_enabled()) launch(native_keyevents_allocate(), IOService::getResourceService(), "key store");
  if (enabled("gts7l-display")) startDisplay();
  gts7l_backlight_start();
}

// ---- GopFramebuffer 要求的函数 ----

// 父类的纯虚函数，或没有提供的可选功能。正常不会被调用
__attribute__((noreturn)) void native_legacy_backend_guard(unsigned slot, void *object, void *caller) {
  panic("Gts7lDisplay: unimplemented display function %u of %p called from %p", slot, object, caller);
}

bool native_legacy_gop_mapping_observed(IOService *, IOMemoryMap *map, uint32_t width, uint32_t height) {
  LOG("mapped %ux%u, %llu bytes", width, height, static_cast<uint64_t>(map->getLength()));
  return true;
}

void native_legacy_registration_observed(IOService *display) { LOG("registered, id %llx", display->getRegistryEntryID()); }

void native_legacy_client_enter(task_t, uint32_t) {}

void native_legacy_client_observed(IOReturn status, IOUserClient *) {
  char name[33] = {};
  proc_selfname(name, sizeof(name));
  if (uint64_t n = increment(&clients); n <= 32 || status) LOG("client %llu: %s (%d), status %x", n, name, proc_selfpid(), status);
}

void native_legacy_pm_observed(unsigned step, IOReturn status, unsigned long state) {
  if (status && status != kIOPMAckImplied) LOG("power step %u state %lu: %x", step, state, status);
}

// 合成器的第一帧到来之前，屏幕上是内核日志；从这里开始不再往屏幕上写
bool native_legacy_prepare_scanout(void) {
  if (!__atomic_exchange_n(&screenTaken, 1, __ATOMIC_ACQ_REL)) {
    ramoops_release_screen();
    // 不用 PE_initialize_console：它还会切换串口控制台，改写启动后已经只读的变量
    initialize_screen(nullptr, kPEDisableScreen);
    LOG("first frame, the log leaves the screen");
  }
  return true;
}

void native_legacy_swap_validation_observed(bool accepted, unsigned reason, const void *, const void *surface) {
  uint64_t n = increment(accepted ? &swaps : &rejected);
  if (!accepted && worthLogging(n)) LOG("swap rejected (%llu), reason %u, surface %p", n, reason, surface);
}

void native_legacy_surface_rejected(uint64_t width, uint64_t height, uint32_t format, uint32_t planes, uint64_t stride,
                                    uint64_t allocation, uint64_t length) {
  if (worthLogging(rejected + 1))
    LOG("surface %llux%llu format %08x planes %u stride %llu size %llu/%llu", width, height, format, planes, stride, allocation, length);
}

void native_legacy_transfer_observed(IOReturn status, const void *, uint64_t bytes) {
  uint64_t n = increment(status ? &failures : &transfers);
  if (worthLogging(n)) LOG("%s %llu, status %x, %llu bytes", status ? "failed transfer" : "frame", n, status, bytes);
}

// kind 1 是全黑的画面
void native_legacy_frame_observed(unsigned kind, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
  if (uint64_t n = kind == 1 ? increment(&blanks) : 0; n && worthLogging(n)) LOG("blank frame %llu", n);
}

void native_legacy_swap_stage(unsigned) {}
void native_legacy_frame_colors_observed(const uint32_t *, const uint64_t *, uint64_t) {}
void native_legacy_copy_timing_observed(uint64_t, uint64_t) {}
void native_legacy_retirement_observed(IOService *) {}
void native_legacy_vsync_observed(unsigned, unsigned) {}

// 还没有 GPU，画面总是由 CPU 复制
bool native_legacy_gpu_offer(void *, IOMemoryDescriptor *, uint64_t, uint32_t, uint32_t, uint32_t) { return false; }
void native_legacy_gpu_fallback_observed(int) {}

// ---- AppleKeyStoreState 要求的函数 ----

bool native_aks_state_enabled(void) { return enabled("aks"); }

uint32_t native_aks_lock_state(void) {
  uint32_t state = 0;
  PE_parse_boot_argn("aks-sls", &state, sizeof(state));
  return state;
}

// 软件密钥由它导出，每次启动必须相同，否则已有的钥匙串条目解不开
size_t native_aks_device_id(uint8_t *out, size_t capacity) {
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  auto *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
  size_t length = id ? min(static_cast<size_t>(id->getLength()), capacity) : 0;
  if (length) memcpy(out, id->getBytesNoCopy(), length);
  else LOG("no unique-chip-id, the key store cannot wrap keys");
  OSSafeReleaseNULL(chosen);
  return length;
}

// -1 表示按组件的默认设置
int native_aks_per_user_not_found(void) { return -1; }
int native_aks_soft_screen_lock(void) { return -1; }

void native_aks_opened(void) {}
void native_aks_call_detail(uint32_t, uint32_t, uint64_t, int32_t) {}
void native_keyevents_open_refused(void) { LOG("key store: open refused"); }

void native_aks_call(uint32_t selector, int32_t result) {
  increment(&keyCalls);
  if (!result) return;
  if (uint64_t n = increment(&keyErrors); worthLogging(n)) LOG("key store: selector %u returned %d (%llu errors in %llu calls)", selector, result, n, keyCalls);
}
}
