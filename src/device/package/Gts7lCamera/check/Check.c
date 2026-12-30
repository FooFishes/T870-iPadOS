// 测试程序：像普通应用那样用 AVFoundation 打开相机、取视频画面、拍一张照片，把每一步的结果写进内核日志。
//
// 模拟器没有显卡，画不出主屏幕，不能点开「相机」。启动参数 gts7l-camera-check=1 时，它代替一个与相机无关的后台程序
// （sleepd，前台优先级，否则在很忙的模拟器里轮不到它运行）由 launchd 启动，见 PluginFiles.cpp。平时不使用。
// iPadOS 只允许系统卷里的程序作为后台服务启动，所以还需要 no-lc=1；它对所有程序都关闭这项检查，只适合在模拟器里用
#include "../plugin/Link.h"

typedef void *id;
typedef void *SEL;
id objc_getClass(const char *);
SEL sel_registerName(const char *);
void objc_msgSend(void);
id objc_allocateClassPair(id parent, const char *name, size_t extra);
void objc_registerClassPair(id);
Boolean class_addMethod(id, SEL, void *, const char *);
id objc_autoreleasePoolPush(void);
void *dlopen(const char *, int);
id dispatch_queue_create(const char *, id);
unsigned sleep(unsigned);
size_t CVPixelBufferGetPlaneCount(CVPixelBufferRef);
CFIndex CFArrayGetCount(CFArrayRef);
CFTypeRef CFArrayGetValueAtIndex(CFArrayRef, CFIndex);
CFIndex CFDataGetLength(CFTypeRef);
const uint8_t *CFDataGetBytePtr(CFTypeRef);
bool MGGetBoolAnswer(CFStringRef);

#define SEND(type, ...) ((type (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
static id call(id object, const char *name) { return SEND(id)(object, sel_registerName(name)); }
static id call1(id object, const char *name, id value) { return SEND(id, id)(object, sel_registerName(name), value); }
static long count(id object, const char *name) { return SEND(long)(object, sel_registerName(name)); }
static bool yes(id object, const char *name) { return SEND(signed char)(object, sel_registerName(name)); }
static bool yes1(id object, const char *name, id value) { return SEND(signed char, id)(object, sel_registerName(name), value); }

static void show(const char *what, id value) {
  char text[300] = "nil";
  if (value) {
    CFStringRef description = (CFStringRef)call(value, "description");
    if (!description || !CFStringGetCString(description, text, sizeof(text), kCFStringEncodingUTF8)) snprintf(text, sizeof(text), "(no text)");
  }
  link_log("check: %s: %s", what, text);
}

static volatile uint32_t frames, drops, photos;
static uint64_t firstTime;

// 每隔一段时间记下画面大小和一行里 8 个点的亮度，彩条的亮度依次变化，全黑或全灰一眼就能看出来
static void frame(id self, SEL name, id output, CMSampleBufferRef sample, id from) {
  (void)self; (void)name; (void)output; (void)from;
  const uint32_t n = ++frames;
  if (n == 1) firstTime = mach_absolute_time();
  if (n != 1 && n % 60) return;
  CVPixelBufferRef picture = (CVPixelBufferRef)CMSampleBufferGetImageBuffer(sample);
  if (!picture) { link_log("check: frame %u has no picture", n); return; }
  const size_t width = CVPixelBufferGetWidth(picture), height = CVPixelBufferGetHeight(picture);
  const uint32_t format = CVPixelBufferGetPixelFormatType(picture);
  const bool planes = CVPixelBufferGetPlaneCount(picture) != 0;
  const int error = CVPixelBufferLockBaseAddress(picture, 1);
  const uint8_t *base = planes ? CVPixelBufferGetBaseAddressOfPlane(picture, 0) : CVPixelBufferGetBaseAddress(picture);
  const size_t row = planes ? CVPixelBufferGetBytesPerRowOfPlane(picture, 0) : CVPixelBufferGetBytesPerRow(picture), pixel = planes ? 1 : 4;
  unsigned v[8] = {0};
  for (int i = 0; base && i < 8; i++) v[i] = base[row * (height / 4) + pixel * (width * (2 * (size_t)i + 1) / 16) + (planes ? 0 : 1)];
  CVPixelBufferUnlockBaseAddress(picture, 1);
  link_log("check: frame %u, %zux%zu %08x, lock %d, across %u %u %u %u %u %u %u %u, %llu ms after the first", n, width, height, format, error, v[0], v[1], v[2],
           v[3], v[4], v[5], v[6], v[7], microseconds(mach_absolute_time() - firstTime) / 1000);
}
static void dropped(id self, SEL name, id output, CMSampleBufferRef sample, id from) {
  (void)self; (void)name; (void)output; (void)sample; (void)from;
  drops++;
}
static void photo(id self, SEL name, id output, id result, id error) {
  (void)self; (void)name; (void)output;
  photos++;
  if (error) { show("photo error", error); return; }
  CFTypeRef data = call(result, "fileDataRepresentation");
  const uint8_t *b = data ? CFDataGetBytePtr(data) : NULL;
  link_log("check: photo of %ld bytes, starts with %02x%02x%02x%02x", data ? CFDataGetLength(data) : 0, b ? b[0] : 0, b ? b[1] : 0, b ? b[2] : 0, b ? b[3] : 0);
}

// 会话被系统中断或出错时，原因只在通知里
static void notice(id self, SEL name, id message) {
  (void)self; (void)name;
  show("notice", call(message, "name"));
  show("because", call(message, "userInfo"));
}

static id delegate(void) {
  id type = objc_allocateClassPair(objc_getClass("NSObject"), "CameraCheck", 0);
  class_addMethod(type, sel_registerName("captureOutput:didOutputSampleBuffer:fromConnection:"), (void *)frame, "v40@0:8@16^{opaqueCMSampleBuffer=}24@32");
  class_addMethod(type, sel_registerName("captureOutput:didDropSampleBuffer:fromConnection:"), (void *)dropped, "v40@0:8@16^{opaqueCMSampleBuffer=}24@32");
  class_addMethod(type, sel_registerName("captureOutput:didFinishProcessingPhoto:error:"), (void *)photo, "v40@0:8@16@24@32");
  class_addMethod(type, sel_registerName("notice:"), (void *)notice, "v24@0:8@16");
  objc_registerClassPair(type);
  return call(type, "new");
}

static void run(void) {
  const CFStringRef video = CFSTR("vide");
  id Device = objc_getClass("AVCaptureDevice");
  link_log("check: classes %d, permission %ld", Device != NULL, Device ? ((long (*)(id, SEL, CFStringRef))objc_msgSend)(Device, sel_registerName("authorizationStatusForMediaType:"), video) : -1);
  // 主屏幕按这一项决定要不要显示「相机」
  link_log("check: still-camera %d, front %d, rear %d", MGGetBoolAnswer(CFSTR("still-camera")), MGGetBoolAnswer(CFSTR("front-facing-camera")),
           MGGetBoolAnswer(CFSTR("rear-facing-camera")));
  if (!Device) return;
  CFArrayRef devices = NULL;
  for (int i = 0; i < 30 && (!devices || !CFArrayGetCount(devices)); i++) { if (i) sleep(5); devices = call1(Device, "devicesWithMediaType:", (id)video); }
  const CFIndex found = devices ? CFArrayGetCount(devices) : 0;
  link_log("check: %ld cameras", found);
  for (CFIndex i = 0; i < found; i++) {
    id device = (id)CFArrayGetValueAtIndex(devices, i);
    show("camera", call(device, "localizedName"));
    link_log("check: %ld formats", count(call(device, "formats"), "count"));
  }
  if (!found) return;
  id error = NULL, device = (id)CFArrayGetValueAtIndex(devices, 0);
  id input = SEND(id, id, id *)(objc_getClass("AVCaptureDeviceInput"), sel_registerName("deviceInputWithDevice:error:"), device, &error);
  if (!input) { show("input error", error); return; }
  id session = call(objc_getClass("AVCaptureSession"), "new"), output = call(objc_getClass("AVCaptureVideoDataOutput"), "new"),
     stills = call(objc_getClass("AVCapturePhotoOutput"), "new"), target = delegate();
  CFMutableDictionaryRef settings = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  const int32_t bgra = 'BGRA';
  CFDictionarySetValue(settings, kCVPixelBufferPixelFormatTypeKey, CFNumberCreate(NULL, kCFNumberSInt32Type, &bgra));
  call1(output, "setVideoSettings:", (id)settings);
  SEND(void, id, id)(output, sel_registerName("setSampleBufferDelegate:queue:"), target, dispatch_queue_create("camera.check", NULL));
  call(session, "beginConfiguration");
  call1(session, "setSessionPreset:", (id)CFSTR("AVCaptureSessionPreset1280x720"));
  const bool canInput = yes1(session, "canAddInput:", input);
  if (canInput) call1(session, "addInput:", input);
  const bool canOutput = yes1(session, "canAddOutput:", output);
  if (canOutput) call1(session, "addOutput:", output);
  const bool canPhoto = yes1(session, "canAddOutput:", stills);
  if (canPhoto) call1(session, "addOutput:", stills);
  call(session, "commitConfiguration");
  link_log("check: input %d, video output %d, photo output %d", canInput, canOutput, canPhoto);
  id center = call(objc_getClass("NSNotificationCenter"), "defaultCenter");
  const CFStringRef names[] = {CFSTR("AVCaptureSessionWasInterruptedNotification"), CFSTR("AVCaptureSessionRuntimeErrorNotification")};
  for (int i = 0; i < 2; i++)
    SEND(void, id, SEL, CFStringRef, id)(center, sel_registerName("addObserver:selector:name:object:"), target, sel_registerName("notice:"), names[i], NULL);
  // 系统只让占满屏幕的应用使用相机，这个程序没有画面，所以申请与其他应用同时使用
  const bool shared = yes(session, "isMultitaskingCameraAccessSupported");
  if (shared) SEND(void, signed char)(session, sel_registerName("setMultitaskingCameraAccessEnabled:"), 1);
  link_log("check: sharing the camera %d", shared);
  call(session, "startRunning");
  link_log("check: started, running %d, interrupted %d", yes(session, "isRunning"), yes(session, "isInterrupted"));
  for (int i = 0; i < 6; i++) {
    sleep(5);
    link_log("check: running %d, interrupted %d, %u frames, %u dropped", yes(session, "isRunning"), yes(session, "isInterrupted"), frames, drops);
    if (i == 2 && canPhoto && frames)
      SEND(void, id, id)(stills, sel_registerName("capturePhotoWithSettings:delegate:"), call(objc_getClass("AVCapturePhotoSettings"), "photoSettings"), target);
  }
  call(session, "stopRunning");
  link_log("check: stopped after %u frames, %u dropped, %u photos; outputs %ld", frames, drops, photos, count(call(session, "outputs"), "count"));
}

int main(void) {
  objc_autoreleasePoolPush();
  link_log("check: started, AVFoundation %s", dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", 2) ? "loaded" : "missing");
  run();
  link_log("check: done");
  for (;;) sleep(3600);                // 退出的话 launchd 会反复启动它
}
