#include "Notify.h"
#include "Link.h"
#include "Stream.h"

typedef void *dispatch_queue;
dispatch_queue dispatch_queue_create(const char *name, const void *attributes);
void dispatch_async(dispatch_queue, void (^)(void));

// 这几个接口没有公开。用到时才找，找不到只是少一个通知，不会使插件不能加载
typedef CFTypeRef (*center_function)(void);
typedef OSStatus (*post_function)(CFTypeRef center, CFStringRef name, CFTypeRef object, CFDictionaryRef payload);

// 一个一个地发，先后次序与发生时相同
static dispatch_queue queue(void) {
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  static dispatch_queue one;
  pthread_mutex_lock(&lock);
  if (!one) one = dispatch_queue_create("org.t870.camera.notices", NULL);
  pthread_mutex_unlock(&lock);
  return one;
}

void notify(CMBaseObjectRef stream, enum notice what, uint32_t number) {
  void *const everywhere = (void *)-2;                      // RTLD_DEFAULT
  const char *name = what == NOTICE_NO_FRAMES ? "kFigCaptureStreamNotification_FrameReceiveTimeout" : "kFigCaptureStreamNotification_StillImageCaptureFailure";
  center_function center = (center_function)dlsym(everywhere, "FigCaptureDeviceGetNotificationCenter");
  post_function post = (post_function)dlsym(everywhere, "CMNotificationCenterPostNotification");
  const CFStringRef *constant = dlsym(everywhere, name);
  if (!center || !post || !constant) { link_error("%s cannot be sent (%d, %d, %d)", name, center != NULL, post != NULL, constant != NULL); return; }
  const CFStringRef text = *constant;
  // 收到通知的一方就在发出通知的线程上处理，可能会来停止采集，而停止要等采集线程结束。所以不能在采集线程上发
  CFRetain(stream);
  dispatch_async(queue(), ^{
    // 核对之后、对方处理之前，仍有极短的时间可能重新开始，这里没有办法排除：通知本身带不了编号
    if (what == NOTICE_NO_FRAMES && !stream_running(stream, number)) link_error("%s of capture %u is out of date, not sent", name, number);
    else {
      const OSStatus status = post(center(), text, stream, NULL);
      link_error("sent %s for %u (%d)", name, number, (int)status);
    }
    CFRelease(stream);
  });
}
