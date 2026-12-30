// 从 A10X 起，CMCapture 给每个镜头都写上「支持 HEVC 和 HEIF」，与我们的配置文件无关，相机应用因此拍 HEIC、录 HEVC。
// 这两种都要硬件编码器，平板上没有，照片在编码时失败（-12782）。JPEG 有系统自带的软件编码，H.264 见 Encoder.c。
// 所以在镜头登记时去掉这几项，只改平板自己的镜头，外接的相机不受影响。这只改变可选的格式，不表示能录像，见 Encoder.c。
// 录像时应用从镜头提供的格式里选，自己改用 H.264；
// 拍照时它只看「设置 > 相机 > 格式」，选项由内核改成「兼容性最佳」，见 ../PluginFiles.cpp。用户又选回「高效」时，应用一定会要 HEIC，
// 而镜头没有声明 HEIF 时系统库抛出异常，应用退出（-[AVCapturePhotoOutput _HEVCAndHEIFAreAvailableForSourceDevice:] 只看 HEIF 这一项）。
// 所以那时保留 HEIF：照片在编码时失败，应用得到错误，预览和录像照常。
// 来源：对 iPadOS 17.7 的 CMCapture、CMPhoto 和 CameraUI 的反汇编
#include "Codecs.h"
#include "Link.h"
#include "Objc.h"

static uintptr_t (*add_sources)(object, selector, CFArrayRef);

// 机器自带的镜头都用这个开头的编号，后面是第几个（FigCaptureCreateSourceInfoArrayFromDeviceAndModelSpecificPlist）。平板上它们都由本插件提供
static bool built_in(CFDictionaryRef source) {
  CFDictionaryRef attributes = CFGetTypeID(source) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(source, CFSTR("Attributes")) : NULL;
  CFTypeRef name = attributes && CFGetTypeID(attributes) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(attributes, CFSTR("UniqueID")) : NULL;
  return name && CFGetTypeID(name) == CFStringGetTypeID() && CFStringHasPrefix(name, CFSTR("com.apple.avfoundation.avcapturedevice.built-in_video:"));
}

// 换成副本再改：原来的字典可能来自系统的缓存，也可能不允许修改
static CFTypeRef copy_without(CFDictionaryRef source, CFIndex *removed) {
  const CFStringRef unusable[] = {CFSTR("HEVC"), CFSTR("PrefersHEVC"), CFSTR("HEIF")};
  const unsigned count = link_info()->parts & CAMERA_PART_JPEG ? 3 : 2;
  CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, source);
  CFDictionaryRef old = CFDictionaryGetValue(source, CFSTR("Attributes"));
  CFMutableDictionaryRef attributes = copy ? CFDictionaryCreateMutableCopy(NULL, 0, old) : NULL;
  if (!attributes) { if (copy) CFRelease(copy); return NULL; }
  for (unsigned i = 0; i < count; i++) {
    *removed += CFDictionaryGetValue(attributes, unusable[i]) != NULL;
    CFDictionaryRemoveValue(attributes, unusable[i]);
  }
  CFDictionarySetValue(copy, CFSTR("Attributes"), attributes);
  CFRelease(attributes);
  return copy;
}

// 内存不够、改不成时，宁可少报一个镜头，也不把用不了的格式报上去
static uintptr_t add_usable_sources(object self, selector name, CFArrayRef sources) {
  const CFIndex count = sources ? CFArrayGetCount(sources) : 0;
  CFMutableArrayRef usable = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
  if (!usable) { link_error("no memory to change the list of sources, %ld NOT added", (long)count); return add_sources(self, name, NULL); }
  CFIndex removed = 0, own = 0, failed = 0;
  for (CFIndex i = 0; i < count; i++) {
    CFTypeRef source = CFArrayGetValueAtIndex(sources, i), copy = NULL;
    if (built_in(source)) {
      own++;
      if (!(copy = copy_without(source, &removed))) { failed++; continue; }
    }
    CFArrayAppendValue(usable, copy ? copy : source);
    if (copy) CFRelease(copy);
  }
  link_log("%ld sources, %ld of them our cameras, %ld HEVC and HEIF entries removed", (long)count, (long)own, (long)removed);
  if (failed) link_error("%ld cameras could NOT be changed and were left out", (long)failed);
  if (!(link_info()->parts & CAMERA_PART_JPEG)) link_error("photos will FAIL: Settings > Camera > Formats is not Most Compatible");
  const uintptr_t result = add_sources(self, name, usable);
  CFRelease(usable);
  return result;
}

void codecs_start(void) {
  object class = objc_getClass("FigCaptureSourceBackings");
  const void *method = class ? class_getInstanceMethod(class, sel_registerName("addSourceInfoDictionaries:")) : NULL;
  if (!method) { link_error("the list of sources was not found, photos will be HEIC and fail"); return; }
  add_sources = (uintptr_t (*)(object, selector, CFArrayRef))method_getImplementation(method);
  method_setImplementation(method, (void *)add_usable_sources);
}
