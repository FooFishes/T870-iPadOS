#include "Notify.h"
#include "Link.h"

typedef void *dispatch_queue;
dispatch_queue dispatch_get_global_queue(intptr_t priority, uintptr_t flags);
void dispatch_async(dispatch_queue, void (^)(void));

// 这几个接口没有公开。用到时才找，找不到只是少一个通知，不会使插件不能加载
typedef CFTypeRef (*center_function)(void);
typedef OSStatus (*post_function)(CFTypeRef center, CFStringRef name, CFTypeRef object, CFDictionaryRef payload);

void notify(CMBaseObjectRef stream, enum notice what) {
  void *const everywhere = (void *)-2;                      // RTLD_DEFAULT
  const char *name = what == NOTICE_NO_FRAMES ? "kFigCaptureStreamNotification_FrameReceiveTimeout" : "kFigCaptureStreamNotification_StillImageCaptureFailure";
  center_function center = (center_function)dlsym(everywhere, "FigCaptureDeviceGetNotificationCenter");
  post_function post = (post_function)dlsym(everywhere, "CMNotificationCenterPostNotification");
  const CFStringRef *constant = dlsym(everywhere, name);
  if (!center || !post || !constant) { link_error("%s cannot be sent (%d, %d, %d)", name, center != NULL, post != NULL, constant != NULL); return; }
  const CFStringRef text = *constant;
  // 收到通知的一方就在发出通知的线程上处理，可能会来停止采集，而停止要等采集线程结束。所以不能在采集线程上发
  CFRetain(stream);
  dispatch_async(dispatch_get_global_queue(0, 0), ^{
    const OSStatus status = post(center(), text, stream, NULL);
    link_error("sent %s (%d)", name, (int)status);
    CFRelease(stream);
  });
}
