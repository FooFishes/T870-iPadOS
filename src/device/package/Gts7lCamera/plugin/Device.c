// 相机设备（FigCaptureDevice 对象）。CMCapture 加载本插件后只调用 H13ISPCaptureDeviceCreate，其余都通过对象里的函数表
#include "Link.h"
#include "Stream.h"
#include "Values.h"
#include "Watch.h"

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
// 系统放弃这个设备（例如收到断流的通知）时，不一定先停止每个镜头
static OSStatus device_invalidate(CMBaseObjectRef object) {
  struct device *d = storage(object);
  pthread_mutex_lock(&d->lock);
  CFTypeRef streams = CFDictionaryGetValue(d->values.current, CFSTR("StreamArray"));
  if (streams) CFRetain(streams);
  pthread_mutex_unlock(&d->lock);
  for (CFIndex i = 0; streams && i < CFArrayGetCount(streams); i++) stream_stop((CMBaseObjectRef)CFArrayGetValueAtIndex(streams, i));
  if (streams) CFRelease(streams);
  return 0;
}
static CFStringRef device_describe(CMBaseObjectRef object) { (void)object; return CFRetain(CFSTR("T870 camera")); }
// 只有一个使用者，不需要争用
static OSStatus control(CMBaseObjectRef object, CFArrayRef streams, CFTypeRef options) { (void)object; (void)streams; (void)options; return 0; }

static const CMBaseClass base = {.version = 1, .storage = sizeof(struct device), .invalidate = device_invalidate, .finalize = device_finalize,
                                 .describe = device_describe, .copy = device_copy, .set = device_set};
static const FigCaptureDeviceClass class = {.version = 2, .request = control, .relinquish = control};
static const CMBaseVTable table = {NULL, &base, &class};

__attribute__((visibility("default"))) OSStatus H13ISPCaptureDeviceCreate(CFAllocatorRef allocator, CFTypeRef options, CMBaseObjectRef *out) {
  if (!out) return kCMBaseObjectError_ParamErr;
  *out = NULL;
  if (!link_open()) return kCMBaseObjectError_ValueNotAvailable;
  const struct camera_info *info = link_info();
  // 系统按格式表认镜头。表不是我们的时，继续下去只会得到对不上的配置，所以在这里就说没有相机。记住的结果可能是内核检查之前的，先再问一次
  if (!(link_parts(false) & CAMERA_PART_FORMATS) && !(link_parts(true) & CAMERA_PART_FORMATS)) { link_error("device NOT created: iPadOS does not see our list of formats"); return kCMBaseObjectError_ValueNotAvailable; }
  watch_start();
  char text[200];
  text_of(options, text, sizeof(text));
  link_log("create device, %u cameras, options %s", info->streams, text);

  CMBaseObjectRef object = NULL;
  OSStatus status = CMDerivedObjectCreate(allocator, &table, FigCaptureDeviceGetClassID(), &object);
  if (status) { link_error("device object failed (%d)", (int)status); return status; }
  struct device *d = storage(object);
  pthread_mutex_init(&d->lock, NULL);
  values_init(&d->values, "device");
  CFMutableArrayRef streams = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
  if (!streams) { link_error("no memory for the list of cameras"); CFRelease(object); return kCMBaseObjectError_AllocationFailed; }
  for (uint32_t i = 0; i < info->streams; i++) {
    CMBaseObjectRef stream = NULL;
    const OSStatus made = stream_create(i, &stream);
    if (made) { link_error("stream %u failed (%d)", i, (int)made); status = made; continue; }
    CFArrayAppendValue(streams, stream);
    CFRelease(stream);
  }
  const CFIndex count = CFArrayGetCount(streams);
  values_add(&d->values, CFSTR("StreamArray"), CFSTR("Collection"), CFSTR("ReadOnly"), streams);
  values_add(&d->values, CFSTR("Clock"), CFSTR("Clock"), CFSTR("ReadOnly"), CMClockGetHostTimeClock());
  CFRelease(streams);
  if (!count) {                                // 没有镜头的设备对系统没有用处，应用只会一直等。下次打开时会重新创建
    CFRelease(object);
    status = status ? status : kCMBaseObjectError_ValueNotAvailable;
    link_error("device NOT created, no camera of %u works (%d)", info->streams, (int)status);
    return status;
  }
  *out = object;
  link_log("device created, %ld of %u cameras", (long)count, info->streams);
  return 0;
}
