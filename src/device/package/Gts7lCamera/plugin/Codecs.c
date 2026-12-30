// 从 A10X 起，CMCapture 给每个镜头都写上「支持 HEVC 和 HEIF」，与我们的配置文件无关，相机应用因此拍 HEIC、录 HEVC。
// 这两种都要硬件编码器，平板上没有，照片在编码时失败（-12782）。JPEG 有系统自带的软件编码，H.264 见 Encoder.c。
// 所以在镜头登记时去掉这几项。录像时应用从镜头提供的格式里选，自己改用 H.264；
// 拍照时它只看「设置 > 相机 > 格式」，选项由内核改成「兼容性最佳」，见 ../PluginFiles.cpp。
// 来源：对 iPadOS 17.7 的 CMCapture、CMPhoto 和 CameraUI 的反汇编
#include "Codecs.h"
#include "Link.h"
#include "Objc.h"

static uintptr_t (*add_sources)(object, selector, CFArrayRef);

// 换成副本再改：原来的字典可能来自系统的缓存，也可能不允许修改
static CFTypeRef copy_without(CFDictionaryRef source, CFIndex *removed) {
  const CFStringRef unusable[] = {CFSTR("HEVC"), CFSTR("HEIF"), CFSTR("PrefersHEVC")};
  CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, source);
  CFDictionaryRef old = CFDictionaryGetValue(source, CFSTR("Attributes"));
  CFMutableDictionaryRef attributes = copy && old ? CFDictionaryCreateMutableCopy(NULL, 0, old) : NULL;
  if (attributes) {
    for (unsigned i = 0; i < sizeof(unusable) / sizeof(*unusable); i++) {
      *removed += CFDictionaryGetValue(attributes, unusable[i]) != NULL;
      CFDictionaryRemoveValue(attributes, unusable[i]);
    }
    CFDictionarySetValue(copy, CFSTR("Attributes"), attributes);
    CFRelease(attributes);
  }
  return copy;
}

static uintptr_t add_usable_sources(object self, selector name, CFArrayRef sources) {
  const CFIndex count = sources ? CFArrayGetCount(sources) : 0;
  CFMutableArrayRef usable = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
  if (!usable) return add_sources(self, name, sources);
  CFIndex removed = 0;
  for (CFIndex i = 0; i < count; i++) {
    CFTypeRef copy = copy_without(CFArrayGetValueAtIndex(sources, i), &removed);
    CFArrayAppendValue(usable, copy ? copy : CFArrayGetValueAtIndex(sources, i));
    if (copy) CFRelease(copy);
  }
  link_log("%ld sources, %ld HEVC and HEIF entries removed", (long)count, (long)removed);
  const uintptr_t result = add_sources(self, name, usable);
  CFRelease(usable);
  return result;
}

void codecs_start(void) {
  object class = objc_getClass("FigCaptureSourceBackings");
  const void *method = class ? class_getInstanceMethod(class, sel_registerName("addSourceInfoDictionaries:")) : NULL;
  if (!method) { link_log("the list of sources was not found, photos will be HEIC and fail"); return; }
  add_sources = (uintptr_t (*)(object, selector, CFArrayRef))method_getImplementation(method);
  method_setImplementation(method, (void *)add_usable_sources);
}
