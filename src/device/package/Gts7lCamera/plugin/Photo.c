// 系统自己的日志把照片的格式、大小都换成 <private>，出错时看不出是哪一步。这里在照片进出 CMCapture 的两处各记一行：
// 应用要的格式和尺寸；交给应用的文件的种类、大小，以及结构是否完整。只记数字，不记画面
#include "Photo.h"
#include "Jpeg.h"
#include "Link.h"
#include "Objc.h"
#include "Values.h"

static uintptr_t (*capture)(object, selector, object);
static void (*deliver)(object, selector, CMSampleBufferRef, object);

static uintptr_t show_request(object self, selector name, object settings) {
  char text[400];
  text_of(send(settings, "description"), text, sizeof(text));
  link_log("photo wanted: %s", text);
  return capture(self, name, settings);
}

// 编码和文件的种类是四个字符合成的一个数
static void show_kind(CFTypeRef value, char text[24]) {
  uint32_t kind = 0;
  if (!value || CFGetTypeID(value) != CFNumberGetTypeID() || !CFNumberGetValue(value, kCFNumberSInt32Type, &kind)) { text_of(value, text, 24); return; }
  for (int i = 0; i < 4; i++) {
    const char c = (char)(kind >> (24 - 8 * i));
    if (c < ' ' || c > '~') { snprintf(text, 24, "%u", kind); return; }
    text[i] = c;
  }
  text[4] = 0;
}

static void show_photo(object self, selector name, CMSampleBufferRef photo, object input) {
  IOSurfaceRef file = photo ? CMGetAttachment(photo, CFSTR("EncodedImageSurface"), NULL) : NULL;
  if (file && CFGetTypeID(file) == IOSurfaceGetTypeID()) {
    char codec[24], kind[24];
    show_kind(CMGetAttachment(photo, CFSTR("EncodedImageCodecType"), NULL), codec);
    show_kind(CMGetAttachment(photo, CFSTR("EncodedImageFileType"), NULL), kind);
    CFTypeRef number = CMGetAttachment(photo, CFSTR("EncodedImageSurfaceSize"), NULL);
    int32_t size = 0;
    if (number && CFGetTypeID(number) == CFNumberGetTypeID()) CFNumberGetValue(number, kCFNumberSInt32Type, &size);
    struct jpeg about = {0};
    bool jpeg = false;
    if (size > 0 && (size_t)size <= IOSurfaceGetAllocSize(file) && !IOSurfaceLock(file, kIOSurfaceLockReadOnly, NULL)) {
      const uint8_t *data = IOSurfaceGetBaseAddress(file);
      jpeg = data && jpeg_check(data, (size_t)size, &about);
      IOSurfaceUnlock(file, kIOSurfaceLockReadOnly, NULL);
    }
    link_log("photo: codec %s, file %s, %d bytes, %s %ux%u, %s, thumbnail %s, preview %s", codec, kind, size, jpeg ? "JPEG" : "NOT A JPEG", about.width,
             about.height, about.complete ? "complete" : "NOT COMPLETE", about.thumbnail ? "yes" : "NO",
             CMGetAttachment(photo, CFSTR("PreviewSurface"), NULL) || CMGetAttachment(photo, CFSTR("PreviewPixelBuffer"), NULL) ? "yes" : "NO");
  } else link_log("photo: without an encoded file");
  deliver(self, name, photo, input);
}

static bool replace(const char *class_name, const char *name, void *code, void **old) {
  object class = objc_getClass(class_name);
  const void *method = class ? class_getInstanceMethod(class, sel_registerName(name)) : NULL;
  if (!method) return false;
  *old = method_getImplementation(method);
  method_setImplementation(method, code);
  return true;
}

void photo_start(void) {
  const bool wanted = replace("BWStillImageCoordinatorNode", "captureStillImageNowWithSettings:", (void *)show_request, (void **)&capture);
  const bool given = replace("BWStillImageSampleBufferSinkNode", "renderSampleBuffer:forInput:", (void *)show_photo, (void **)&deliver);
  if (!wanted || !given) link_log("photos will not be logged (%d, %d)", wanted, given);
}
