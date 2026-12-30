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
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include "ScreenState.h"

#define LOG(format, ...) IOLog("Gts7lDisplay: " format "\n", ##__VA_ARGS__)

extern "C" {
IOService *native_legacy_display_allocate(void);
IOService *native_keyevents_allocate(void);
// NativeGOPPresenter.cpp：把画面交给 backboardd 里的 Metal 插件，由 GPU 复制到屏幕
IOService *native_gop_presenter_create(void);
void native_gop_presenter_set_source(IOService *presenter, IOService *nub);
bool native_gop_gpu_offer(IOService *presenter, void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height, uint32_t format);
extern volatile uint64_t native_gop_gpu_offers, native_gop_gpu_completions, native_gop_gpu_failures, native_gop_gpu_abandoned;
extern volatile uint32_t native_legacy_formats[10], native_legacy_swapstat[16];   // NativeLegacyDisplay.cpp
bool native_aks_state_enabled(void);
void ramoops_release_screen(void);  // ramoops-console.patch
void gts7l_backlight_start(void);   // Backlight.cpp
void gts7l_backlight_power(bool on);
void gts7l_scanout_start(uint64_t base, uint64_t rowBytes, uint64_t rows);  // Scanout.cpp
void gts7l_scanout_show_first(void);
void gts7l_scanout_report(void);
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

IOService *presenter;   // 启动参数 fb-gpu=1 时才有

// 屏幕内存对 CPU 不经缓存，复制一帧要一百多毫秒，而且不等 GPU 画完；GPU 复制排在绘制之后，只要几毫秒
void startPresenter(IOService *nub) {
  IOService *service = native_gop_presenter_create();
  if (!service) return;
  native_gop_presenter_set_source(service, nub);
  service->retain();
  // 不能挂在显示节点下面：显示驱动会列举那个节点的子项
  if (launch(service, IOService::getResourceService(), "GPU output")) presenter = service;
  else service->release();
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
    if (enabled("fb-gpu")) startPresenter(nub);
    if (presenter) gts7l_scanout_start(video.v_baseAddr, video.v_rowBytes, video.v_height);
    launch(native_legacy_display_allocate(), nub, "display");
    nub->release();
  }
}

volatile uint64_t clients, swaps, rejected, transfers, failures, blanks, keyCalls, keyErrors;
volatile uint32_t screenTaken;
ScreenState screen;                      // 只在显示组件的工作循环里改动，blankScreen 别处也读
volatile uint64_t copyTicks, copies;

uint64_t nanoseconds(uint64_t ticks) {
  uint64_t ns;
  absolutetime_to_nanoseconds(ticks, &ns);
  return ns;
}

// 系统提交的两帧之间隔了多久（真正显示出来的间隔由 Scanout.cpp 统计），以及 GPU 复制一帧用了多久（从交给插件到插件说完成）。同一时刻最多有一帧在复制
constexpr unsigned intervalLimits[] = {10, 19, 36, 100};   // 毫秒，大致是 120、60、30 和 10 帧每秒；更久的算停顿
volatile uint64_t offered, copying, intervals[5], gpuTicks, gpuCopies, gpuLongest, lateTicks;

uint64_t frameOffered() {
  uint64_t now = mach_absolute_time(), last = offered, ms = nanoseconds(now - last) / 1000000;
  offered = now;
  unsigned i = 0;
  while (i < 4 && ms >= intervalLimits[i]) i++;
  if (last) increment(&intervals[i]);
  return now;
}

void frameCopied(bool byProcessor) {
  uint64_t since = __atomic_exchange_n(&copying, 0, __ATOMIC_ACQ_REL), ticks = mach_absolute_time() - since;
  // CPU 只画在第一块。GPU 复制失败后改由 CPU 复制时，since 是失败的那一次留下的
  if (byProcessor || !since) return gts7l_scanout_show_first();
  __atomic_fetch_add(&gpuTicks, ticks, __ATOMIC_RELAXED);
  increment(&gpuCopies);
  if (ticks > gpuLongest) gpuLongest = ticks;
}

void reportTiming() {
  static uint64_t seen[5], seenTicks, seenCopies, seenLate;
  uint64_t now[5], ticks = gpuTicks, count = gpuCopies, late = lateTicks, longest = gpuLongest;
  for (unsigned i = 0; i < 5; i++) now[i] = intervals[i];
  gpuLongest = 0;
  LOG("submitted, intervals under %u ms: %llu, %u: %llu, %u: %llu, %u: %llu, longer: %llu; GPU copy %llu us, longest %llu us; %llu late refresh ticks",
      intervalLimits[0], now[0] - seen[0], intervalLimits[1], now[1] - seen[1], intervalLimits[2], now[2] - seen[2], intervalLimits[3], now[3] - seen[3],
      now[4] - seen[4], count > seenCopies ? nanoseconds(ticks - seenTicks) / 1000 / (count - seenCopies) : 0, nanoseconds(longest) / 1000, late - seenLate);
  memcpy(seen, now, sizeof(seen));
  seenTicks = ticks, seenCopies = count, seenLate = late;
}

// 有画面时每隔 5 秒记录一次帧数和耗时。formats：5 直接显示，6、7 由 GPU 复制，8、9 由 CPU 复制，后一个是半精度浮点的画面
void reportFrames() {
  static volatile uint64_t next;
  static uint64_t since, seenFrames, seenTicks, seenCopies;
  static uint32_t seen[10], seenSlow;
  uint64_t now = mach_absolute_time(), due = next, period;
  if (now < due) return;
  nanoseconds_to_absolutetime(5 * NSEC_PER_SEC, &period);
  if (!__atomic_compare_exchange_n(&next, &due, now + period, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
  uint64_t frames = transfers, ticks = copyTicks, count = copies;
  uint32_t paths[10], slow = native_legacy_swapstat[12];
  for (unsigned i = 0; i < 10; i++) paths[i] = native_legacy_formats[i];
  if (since)
    LOG("%llu frames in %llu ms: direct %u, GPU %u + %u, CPU %u + %u, CPU copy %llu us; %u took over 100 ms; GPU copies %llu, done %llu, failed %llu, given up %llu",
        frames - seenFrames, nanoseconds(now - since) / 1000000, paths[5] - seen[5], paths[6] - seen[6], paths[7] - seen[7], paths[8] - seen[8], paths[9] - seen[9],
        count > seenCopies ? nanoseconds(ticks - seenTicks) / 1000 / (count - seenCopies) : 0, slow - seenSlow, native_gop_gpu_offers,
        native_gop_gpu_completions, native_gop_gpu_failures, native_gop_gpu_abandoned);
  reportTiming();
  gts7l_scanout_report();
  memcpy(seen, paths, sizeof(seen));
  since = now, seenFrames = frames, seenTicks = ticks, seenCopies = count, seenSlow = slow;
}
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

static bool followFrame(bool ok) {
  const ScreenState::Result result = screen.finished(ok);
  if (result.changed) {
    gts7l_backlight_power(result.on);
    thread_wakeup(static_cast<event_t>(&screen));
  }
  return result.byProcessor;
}

// 直接显示的一帧。它不经过复制，组件不会再调用下面的函数
void gts7l_display_frame_shown(void) {
  increment(&transfers);
  frameOffered();
  followFrame(true);
  reportFrames();
}

void native_legacy_transfer_observed(IOReturn status, const void *, uint64_t bytes) {
  uint64_t n = increment(status ? &failures : &transfers);
  if (worthLogging(n)) LOG("%s %llu, status %x, %llu bytes", status ? "failed transfer" : "frame", n, status, bytes);
  const bool byProcessor = followFrame(!status);   // 失败也要调用，否则空白画面的标志会留给下一帧
  if (status) return;
  frameCopied(byProcessor);
  reportFrames();
}

// kind 1 是系统要求的空白画面，随后会有一次 native_legacy_transfer_observed
void native_legacy_frame_observed(unsigned kind, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
  if (kind == 1) screen.blank();
  if (uint64_t n = kind == 1 ? increment(&blanks) : 0; n && worthLogging(n)) LOG("blank frame %llu", n);
}

bool gts7l_display_blank(void) { return screen.blankScreen; }
// 屏幕亮灭一共变了几次，奇数表示现在熄着
uint32_t gts7l_display_changes(void) { return __atomic_load_n(&screen.changes, __ATOMIC_ACQUIRE); }
// 等到屏幕亮起或者熄灭，次数不再是 seen，最多等这么多毫秒，0 表示一直等。只能在自己的线程里调用
void gts7l_display_wait(uint32_t seen, uint32_t milliseconds) {
  if (milliseconds) assert_wait_timeout(static_cast<event_t>(&screen), THREAD_UNINT, milliseconds, NSEC_PER_MSEC);
  else assert_wait(static_cast<event_t>(&screen), THREAD_UNINT);
  if (gts7l_display_changes() != seen) thread_wakeup(static_cast<event_t>(&screen));   // 登记之后再看一次，刚好在之前变的也不会错过
  thread_block(THREAD_CONTINUE_NULL);
}
void native_legacy_swap_stage(unsigned) {}
void native_legacy_frame_colors_observed(const uint32_t *, const uint64_t *, uint64_t) {}
// 由 CPU 复制的画面，随后会有一次 native_legacy_transfer_observed
void native_legacy_copy_timing_observed(uint64_t ticks, uint64_t) {
  screen.copied();
  __atomic_fetch_add(&copyTicks, ticks, __ATOMIC_RELAXED);
  increment(&copies);
}
void native_legacy_retirement_observed(IOService *) {}
void native_legacy_vsync_observed(unsigned event, unsigned) { if (event == 3) increment(&lateTicks); }

// 返回 false 时这一帧由 CPU 复制，例如插件还没有启动
bool native_legacy_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height, uint32_t format) {
  if (!presenter) return false;
  copying = frameOffered();
  if (native_gop_gpu_offer(presenter, display, memory, stride, width, height, format)) return true;
  copying = 0;
  return false;
}

void native_legacy_gpu_fallback_observed(int status) {
  static volatile uint64_t count;
  copying = 0;
  if (uint64_t n = increment(&count); worthLogging(n)) LOG("GPU copy %llu failed: %x", n, status);
}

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
