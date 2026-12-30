// 相机设备（FigCaptureDevice 对象）。CMCapture 加载本插件后只调用 H13ISPCaptureDeviceCreate，其余都通过对象里的函数表
#include "Link.h"
#include "Stream.h"
#include "Values.h"

struct device { pthread_mutex_t lock; struct values values; };

static struct device *storage(CMBaseObjectRef object) { return CMBaseObjectGetDerivedStorage(object); }

static OSStatus device_copy(CMBaseObjectRef object, CFStringRef key, CFAllocatorRef allocator, void *out) {
  (void)allocator;
  struct device *d = storage(object);
  pthread_mutex_lock(&d->lock);
  const OSStatus status = values_copy(&d->values, key, out);
  pthread_mutex_unlock(&d->lock);
  return status;
}
static OSStatus device_set(CMBaseObjectRef object, CFStringRef key, CFTypeRef value) {
  struct device *d = storage(object);
  pthread_mutex_lock(&d->lock);
  const OSStatus status = values_set(&d->values, key, value);
  pthread_mutex_unlock(&d->lock);
  return status;
}
static void device_finalize(CMBaseObjectRef object) {
  struct device *d = storage(object);
  values_free(&d->values);
  pthread_mutex_destroy(&d->lock);
  link_log("device released");
}
static OSStatus device_invalidate(CMBaseObjectRef object) { (void)object; return 0; }
static CFStringRef device_describe(CMBaseObjectRef object) { (void)object; return CFRetain(CFSTR("T870 camera")); }
// 只有一个使用者，不需要争用
static OSStatus control(CMBaseObjectRef object, CFArrayRef streams, CFTypeRef options) { (void)object; (void)streams; (void)options; return 0; }

static const CMBaseClass base = {.version = 1, .storage = sizeof(struct device), .invalidate = device_invalidate, .finalize = device_finalize,
                                 .describe = device_describe, .copy = device_copy, .set = device_set};
static const FigCaptureDeviceClass class = {.version = 2, .request = control, .relinquish = control};
static const CMBaseVTable table = {NULL, &base, &class};

// CMCapture 遇到不一致的地方会抛出异常，整个 mediaserverd 随之结束，而崩溃报告里没有原因的文字。所以抛出时先记下来
typedef void *(*exception_filter)(void *exception);
exception_filter objc_setExceptionPreprocessor(exception_filter);
void *sel_registerName(const char *);
void objc_msgSend(void);
static exception_filter next_filter;
static void *report(void *exception) {
  char text[400];
  text_of(((CFTypeRef (*)(void *, void *))objc_msgSend)(exception, sel_registerName("reason")), text, sizeof(text));
  link_log("exception: %s", text);
  return next_filter ? next_filter(exception) : exception;
}
static void watch_exceptions(void) {                    // 只装一次，否则会把自己当成下一个
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  static bool watching;
  pthread_mutex_lock(&lock);
  if (!watching) { watching = true; next_filter = objc_setExceptionPreprocessor(report); }
  pthread_mutex_unlock(&lock);
}

__attribute__((visibility("default"))) OSStatus H13ISPCaptureDeviceCreate(CFAllocatorRef allocator, CFTypeRef options, CMBaseObjectRef *out) {
  if (!out) return kCMBaseObjectError_ParamErr;
  *out = NULL;
  if (!link_open()) return kCMBaseObjectError_ValueNotAvailable;
  watch_exceptions();
  char text[200];
  text_of(options, text, sizeof(text));
  const struct camera_info *info = link_info();
  link_log("create device, %u cameras, options %s", info->streams, text);

  CMBaseObjectRef object = NULL;
  OSStatus status = CMDerivedObjectCreate(allocator, &table, FigCaptureDeviceGetClassID(), &object);
  if (status) { link_log("device object failed (%d)", (int)status); return status; }
  struct device *d = storage(object);
  pthread_mutex_init(&d->lock, NULL);
  values_init(&d->values, "device");
  CFMutableArrayRef streams = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
  for (uint32_t i = 0; i < info->streams; i++) {
    CMBaseObjectRef stream = NULL;
    const OSStatus made = stream_create(i, &stream);
    if (made) { link_log("stream %u failed (%d)", i, (int)made); status = made; continue; }
    CFArrayAppendValue(streams, stream);
    CFRelease(stream);
  }
  values_add(&d->values, CFSTR("StreamArray"), CFSTR("Collection"), CFSTR("ReadOnly"), streams);
  values_add(&d->values, CFSTR("Clock"), CFSTR("Clock"), CFSTR("ReadOnly"), CMClockGetHostTimeClock());
  CFRelease(streams);
  *out = object;
  link_log("device created");
  return 0;
}
