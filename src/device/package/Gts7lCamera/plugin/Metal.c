// CMCapture 搭建预览（FigCapturePreviewSinkPipeline）时先要一个 Metal 设备和命令队列，没有就整条放弃，应用只看到黑色。
// 队列其实只有滤镜和人像效果才用，我们的相机没有声明这些；普通预览的旋转和缩放由 VideoToolbox 完成。
// 而 mediaserverd 目前不能使用 GPU（见 GpuService.cpp），所以在没有真设备时交出一个什么也不做的对象，让这一步通过。
// 来源：对 iPadOS 17.7 的 CMCapture 和 CMImaging 的反汇编
#include "Metal.h"
#include "Link.h"
#include "Objc.h"

// 预览的那一处调用在 CMCapture 里的位置。只对它这样做：照片滤镜等其他地方真的会用设备绘制，应当照旧得到「没有」。
// 系统版本不同时位置对不上，结果与没有本文件时相同
enum { PREVIEW_CALL = 0xcd9ec };

struct where { const char *file; const void *base; const char *symbol; const void *address; };
int dladdr(const void *, struct where *);

static object (*create_device)(object, selector);
static object stand_in;

static object new_queue(object self, selector name) { (void)name; return send(self, "retain"); }
static void ignore(object self, selector name, object value) { (void)self; (void)name; (void)value; }

static object device_or_stand_in(object class, selector name) {
  const uintptr_t caller = (uintptr_t)__builtin_return_address(0);
  object device = create_device(class, name);
  if (device) { link_log("CMCapture uses the real Metal device"); return device; }
  struct where where = {0};
  const uintptr_t place = dladdr((const void *)caller, &where) ? caller - (uintptr_t)where.base : 0;
  const bool preview = place == PREVIEW_CALL;
  link_log("no Metal device for the caller at %lx%s", (unsigned long)place, preview ? ", the preview gets a stand-in" : "");
  return preview ? stand_in : NULL;
}

void metal_start(void) {
  object parent = objc_getClass("NSObject"), context = objc_getClass("FigMetalContext");
  const void *method = context ? class_getClassMethod(context, sel_registerName("createMetalDevice")) : NULL;
  object class = parent && method ? objc_allocateClassPair(parent, "T870NoMetal", 0) : NULL;
  if (!class) { link_log("the Metal check was not found"); return; }
  class_addMethod(class, sel_registerName("newCommandQueue"), (void *)new_queue, "@@:");
  class_addMethod(class, sel_registerName("setCompletionQueue:"), (void *)ignore, "v@:@");
  class_addMethod(class, sel_registerName("setSubmissionQueue:"), (void *)ignore, "v@:@");
  objc_registerClassPair(class);
  stand_in = send(class, "new");
  create_device = (object (*)(object, selector))method_getImplementation(method);
  if (stand_in && create_device) method_setImplementation(method, (void *)device_or_stand_in);
}
