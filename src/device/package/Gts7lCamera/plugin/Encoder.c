// 录像要一个 H.264 编码器。系统为这台机型准备的都靠苹果的编码硬件，注册时发现没有硬件就不出现；
// VideoProcessing 里还有一个完整的软件编码器，但系统只登记了它的占位版本（评分 -1，不编码）。这里把真正的那个登记上，评分更高，VideoToolbox 就会选它。
//
// 编码在 mediaserverd 里进行，和本插件同一个进程：VideoToolbox 只在功能开关 SeparateCodecProcess_Encode 打开时才交给 videocodecd，
// 而 iPadOS 17.7 的 CoreMedia.plist 没有这一项。
// 外面包一层，有两个原因：记下每帧用时；CMCapture 逐项设置参数，有一项不认识就整个放弃录像，而软件编码器不认识其中几项。
//
// 编码器的用途（EncoderUsage）决定它压着多少帧才输出。默认的用途要往后看 12 帧，合计压 19 帧，而它不等输出就把结果记在「正在送进去的那一帧」名下：
// 前 19 帧没有结果（-8969），后面的画面都比声音晚 0.63 秒，停止时压着的 19 帧丢失（-50）。用途 1 是视频通话用的，每帧送进去就出来。
// 用途 1 有两个条件，缺一个都不能用，见 ready_for_calls：
// - 偏好设置 UnifiedEncoderMode 为 0，否则它去开苹果的编码硬件，初始化失败。这项设置只登记在本进程里，不写文件；
// - 设备树的 /arm-io 有 compatible，由内核里的相机服务加上（CameraService.cpp）。没有时参数只读到一半，它却照样编码。
// 来源：对 iPadOS 17.7 的 VideoToolbox、VideoProcessing、CMCapture 和 CoreFoundation 的反汇编；0.63 秒由平板上前 19 帧被拒绝推出
#include "Encoder.h"
#include "Link.h"
#include "Values.h"

enum { AVC = 'avc1', NOT_CREATED = -12903, NOT_SUPPORTED = -12900, NOTHING_YET = -8969, FRAME_DROPPED = 2, PART = 150, CALLS = 1, RECORDINGS = 7 };

typedef struct {
  uintptr_t version;
  OSStatus (*start)(CMBaseObjectRef, void *session, uint64_t size, CFDictionaryRef attributes);     // size：低 32 位是宽，高 32 位是高
  OSStatus (*encode)(CMBaseObjectRef, void *frame, CVPixelBufferRef, CMTime at, CMTime duration, CFDictionaryRef options, uint32_t *flags);
  OSStatus (*complete)(CMBaseObjectRef, CMTime until);
  OSStatus (*supported)(CMBaseObjectRef, CFDictionaryRef *);
} EncoderClass;
typedef OSStatus (*create_function)(uint32_t codec, CFAllocatorRef, CMBaseObjectRef *);

struct encoder {
  CMBaseObjectRef inner;
  bool quick;                                    // 用途是 1
  uint32_t frames, dropped, refused, missing;    // missing：按 30 帧算，时间戳之间缺了多少帧
  uint64_t sum, most;                            // 这一段的用时，微秒
  uint32_t part;                                 // 这一段的帧数
  double last;                                   // 上一帧的时间，秒
};

static create_function create_inner;

static struct encoder *storage(CMBaseObjectRef object) { return CMBaseObjectGetDerivedStorage(object); }
static const CMBaseClass *base_of(const struct encoder *e) { return CMBaseObjectGetVTable(e->inner)->base; }
static const EncoderClass *class_of(const struct encoder *e) { return CMBaseObjectGetVTable(e->inner)->derived; }

static void show(struct encoder *e, const char *when) {
  if (!e->part) return;
  link_log("encoder: %s, frame %u, last %u took %u us on average, %u at most, %u dropped, %u refused, %u missing", when, e->frames, e->part,
           (uint32_t)(e->sum / e->part), (uint32_t)e->most, e->dropped, e->refused, e->missing);
  e->sum = e->most = e->part = 0;
}

static OSStatus use(struct encoder *e, int32_t usage) {
  CFNumberRef value = number(usage);
  const OSStatus status = base_of(e)->set ? base_of(e)->set(e->inner, CFSTR("EncoderUsage"), value) : NOT_SUPPORTED;
  CFRelease(value);
  e->quick = !status && usage == CALLS;
  link_log("encoder: usage %d (%d)", usage, (int)status);
  return status;
}

// 用编码器自己的方法查一遍那两个条件，都满足才能换用途
static bool ready_for_calls(void) {
  CFStringRef key = CFSTR("UnifiedEncoderMode"), domain = CFSTR("com.apple.VideoProcessing");
  CFMutableDictionaryRef values = dictionary();
  put(values, key, number(0));
  _CFXPreferencesRegisterDefaultValues(values);
  CFRelease(values);
  Boolean found = 0;
  const CFIndex mode = CFPreferencesGetAppIntegerValue(key, domain, &found);
  const io_object_t bus = IORegistryEntryFromPath(0, "IODeviceTree:/arm-io");
  CFTypeRef chip = bus ? IORegistryEntryCreateCFProperty(bus, CFSTR("compatible"), kCFAllocatorDefault, 0) : NULL;
  const bool named = chip != NULL;
  if (chip) CFRelease(chip);
  if (bus) IOObjectRelease(bus);
  link_log("encoder: mode %ld%s, chip %s", (long)mode, found ? "" : " (not registered)", named ? "named" : "NOT NAMED");
  return found && mode == 0 && named;
}

static OSStatus start(CMBaseObjectRef object, void *session, uint64_t size, CFDictionaryRef attributes) {
  struct encoder *e = storage(object);
  const OSStatus status = class_of(e)->start(e->inner, session, size, attributes);
  if (!status && ready_for_calls()) use(e, CALLS);
  link_log("encoder: %ux%u in %s, process %d -> %d", (uint32_t)size, (uint32_t)(size >> 32), getprogname(), getpid(), (int)status);
  return status;
}

static OSStatus encode(CMBaseObjectRef object, void *frame, CVPixelBufferRef picture, CMTime at, CMTime duration, CFDictionaryRef options, uint32_t *flags) {
  struct encoder *e = storage(object);
  uint32_t own = 0;
  if (!flags) flags = &own;
  const uint64_t begin = mach_absolute_time();
  OSStatus status = class_of(e)->encode(e->inner, frame, picture, at, duration, options, flags);
  if (status && status != NOTHING_YET && e->quick && !e->frames) {   // 参数在第一帧才生效。失败时退回默认的用途：声音和画面差半秒，但能录
    link_log("encoder: usage %d failed on the first frame (%d)", CALLS, (int)status);
    if (!use(e, RECORDINGS)) status = class_of(e)->encode(e->inner, frame, picture, at, duration, options, flags);
  }
  const uint64_t took = microseconds(mach_absolute_time() - begin);
  const double now = at.timescale ? (double)at.value / at.timescale : 0;
  if (e->frames && now > e->last + 0.05) e->missing += (uint32_t)((now - e->last) * 30 + 0.5) - 1;
  e->last = now;
  e->frames++;
  e->part++;
  e->sum += took;
  if (took > e->most) e->most = took;
  if (status) { e->refused++; link_log(status == NOTHING_YET ? "encoder: no output for a frame (%d)" : "encoder: frame refused (%d)", (int)status); }
  if (*flags & FRAME_DROPPED) e->dropped++;
  if (e->frames == 1 || e->part >= PART) show(e, "running");
  return status;
}

static OSStatus complete(CMBaseObjectRef object, CMTime until) {
  struct encoder *e = storage(object);
  const uint64_t begin = mach_absolute_time();
  const OSStatus status = class_of(e)->complete(e->inner, until);
  link_log("encoder: completed in %u us (%d)", (uint32_t)microseconds(mach_absolute_time() - begin), (int)status);
  show(e, "completed");
  return status;
}

static OSStatus supported(CMBaseObjectRef object, CFDictionaryRef *out) {
  struct encoder *e = storage(object);
  return class_of(e)->supported(e->inner, out);
}

static OSStatus copy(CMBaseObjectRef object, CFStringRef key, CFAllocatorRef allocator, void *out) {
  struct encoder *e = storage(object);
  return base_of(e)->copy ? base_of(e)->copy(e->inner, key, allocator, out) : NOT_SUPPORTED;
}

static OSStatus set(CMBaseObjectRef object, CFStringRef key, CFTypeRef value) {
  struct encoder *e = storage(object);
  const OSStatus status = base_of(e)->set ? base_of(e)->set(e->inner, key, value) : NOT_SUPPORTED;
  char name[80], text[120];
  text_of(key, name, sizeof(name));
  text_of(value, text, sizeof(text));
  link_log("encoder: %s = %s%s", name, text, status == NOT_SUPPORTED ? ", not known to it" : status ? ", refused" : "");
  return 0;                                      // 见文件开头
}

static OSStatus invalidate(CMBaseObjectRef object) {
  struct encoder *e = storage(object);
  show(e, "ended");
  return e->inner && base_of(e)->invalidate ? base_of(e)->invalidate(e->inner) : 0;
}
static void finalize(CMBaseObjectRef object) {
  struct encoder *e = storage(object);
  if (e->inner) CFRelease(e->inner);
  e->inner = NULL;
}
static CFStringRef describe(CMBaseObjectRef object) { (void)object; return CFRetain(CFSTR("T870 H.264 encoder")); }

static const CMBaseClass base = {.version = 1, .storage = sizeof(struct encoder), .invalidate = invalidate, .finalize = finalize, .describe = describe,
                                 .copy = copy, .set = set};
static const EncoderClass class = {.version = 1, .start = start, .encode = encode, .complete = complete, .supported = supported};
static const CMBaseVTable table = {NULL, &base, &class};

static OSStatus create(uint32_t codec, CFAllocatorRef allocator, CMBaseObjectRef *out) {
  CMBaseObjectRef inner = NULL, object = NULL;
  OSStatus status = create_inner(codec, allocator, &inner);
  const CMBaseVTable *functions = inner ? CMBaseObjectGetVTable(inner) : NULL;
  const EncoderClass *encoding = functions ? functions->derived : NULL;
  if (!status && !(encoding && encoding->start && encoding->encode && encoding->complete && encoding->supported)) status = NOT_CREATED;
  if (!status) status = CMDerivedObjectCreate(allocator, &table, VTVideoEncoderGetClassID(), &object);
  link_log("encoder created (%d)", (int)status);
  if (status) { if (inner) CFRelease(inner); return status; }
  storage(object)->inner = inner;
  *out = object;
  return 0;
}

void encoder_start(void) {
  if (!link_info()->video) return;
  void *library = dlopen("/System/Library/PrivateFrameworks/VideoProcessing.framework/VideoProcessing", 1);
  create_inner = library ? (create_function)dlsym(library, "H264VideoEncoder_CreateInstance") : NULL;
  if (!create_inner) { link_log("the software encoder was not found"); return; }
  CFMutableDictionaryRef about = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  const int32_t rating = 100;
  CFNumberRef number = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &rating);
  CFDictionarySetValue(about, CFSTR("VTRating"), number);
  CFDictionarySetValue(about, CFSTR("VTIsHardwareAccelerated"), kCFBooleanFalse);
  CFDictionarySetValue(about, CFSTR("CMClassImplementationID"), CFSTR("org.t870.h264"));
  const OSStatus status = VTRegisterVideoEncoderWithInfo(AVC, about, create);
  link_log("software H.264 encoder registered (%d)", (int)status);
  CFRelease(number);
  CFRelease(about);
}
