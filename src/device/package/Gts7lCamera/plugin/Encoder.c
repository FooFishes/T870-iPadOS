// 录像要一个 H.264 编码器。系统为这台机型准备的都靠苹果的编码硬件，注册时发现没有硬件就不出现；
// VideoProcessing 里还有一个完整的软件编码器，但系统只登记了它的占位版本（评分 -1，不编码）。这里把真正的那个登记上，评分更高，VideoToolbox 就会选它。
//
// 编码在 mediaserverd 里进行，和本插件同一个进程：VideoToolbox 只在功能开关 SeparateCodecProcess_Encode 打开时才交给 videocodecd，
// 而 iPadOS 17.7 的 CoreMedia.plist 没有这一项。
// 外面包一层，用来选用途、记下每帧用时和结果。参数和错误都原样交给系统：CMCapture 逐项设置参数，被拒绝的只写一行日志，不会因此放弃录像
// （-[BWVideoCompressorNode _setEncoderCompressionProperties…]），v167 里它设的 8 项也都被接受了，所以没有一项需要隐瞒。
//
// 编码器的用途（EncoderUsage）决定它压着多少帧才输出。默认的用途要往后看 12 帧，合计压 19 帧，而它不等输出就把结果记在「正在送进去的那一帧」名下：
// 前 19 帧没有结果（-8969），后面的画面都比声音晚 0.63 秒，停止时压着的 19 帧丢失（-50）。用途 1 是视频通话用的，每帧送进去就出来。
// 用途 1 有两个条件，缺一个都不能用，见 ready_for_calls：
// - 偏好设置 UnifiedEncoderMode 为 0，否则它去开苹果的编码硬件，初始化失败。这项设置只登记在本进程里，不写文件；
// - 设备树的 /arm-io 有 compatible，由内核里的相机服务加上（CameraService.cpp）。没有时参数只读到一半，它却照样编码。
// 来源：对 iPadOS 17.7 的 VideoToolbox、VideoProcessing、CMCapture 和 CoreFoundation 的反汇编；0.63 秒由平板上前 19 帧被拒绝推出
#include "Encoder.h"
#include "Flow.h"
#include "Link.h"
#include "Objc.h"
#include "Values.h"

enum { AVC = 'avc1', NOT_CREATED = -12903, NOT_SUPPORTED = -12900, NOTHING_YET = -8969, FRAME_DROPPED = 2, PART = 300, CALLS = 1, RECORDINGS = 7 };
enum { CANNOT_RECORD = -0x4019 };                // CMCapture 自己在开始录像的函数里也用这个错误码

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
  int32_t confirmed;                             // 编码器接受了的用途，0 是默认的。请求被拒绝时它仍用着原来的
  OSStatus over;                                 // 换不了用途，这次编码到此为止。之后的每一帧都返回它
  uint32_t frames, waiting, refused, dropped;    // 送进去的；其中当时还没有输出的（正常）、被拒绝的、编码器说丢掉的
  struct rhythm rhythm;                          // 送来之前就缺了的，以及分不清是不是缺了的，见 Flow.h
  uint64_t sum, most;                            // 这一段每次调用的用时，微秒。不是一帧从送进到出来的时间
  uint32_t part;                                 // 这一段的帧数
};

static create_function create_inner;

static struct encoder *storage(CMBaseObjectRef object) { return CMBaseObjectGetDerivedStorage(object); }
static const CMBaseClass *base_of(const struct encoder *e) { return CMBaseObjectGetVTable(e->inner)->base; }
static const EncoderClass *class_of(const struct encoder *e) { return CMBaseObjectGetVTable(e->inner)->derived; }

static void show(struct encoder *e, const char *when) {
  if (!e->part && !e->over) return;              // 已经放弃的没有新的调用，但要写出一共拒绝了多少
  const uint32_t part = e->part ? e->part : 1;
  link_log("encoder: %s, frame %u, last %u calls took %u us on average, %u at most, %u without output yet, %u refused, %u dropped, "
           "judged by time only: %u missing, %u more at the end, %u unclear, %u came late, %u us apart, usage %d", when, e->frames, e->part, (uint32_t)(e->sum / part), (uint32_t)e->most, e->waiting, e->refused, e->dropped, e->rhythm.missing,
           rhythm_tail(&e->rhythm), e->rhythm.unclear, e->rhythm.uneven, (uint32_t)(e->rhythm.step / 1000), (int)e->confirmed);
  e->sum = e->most = e->part = 0;
}

static OSStatus use(struct encoder *e, int32_t usage) {
  CFNumberRef value = number(usage);
  const OSStatus status = base_of(e)->set ? base_of(e)->set(e->inner, CFSTR("EncoderUsage"), value) : NOT_SUPPORTED;
  CFRelease(value);
  if (!status) e->confirmed = usage;
  link_log("encoder: usage %d wanted (%d), %d in use", (int)usage, (int)status, (int)e->confirmed);
  return status;
}

// 用编码器自己的方法查一遍那两个条件，都满足才能换用途
static bool ready_for_calls(void) {
  CFStringRef key = CFSTR("UnifiedEncoderMode"), domain = CFSTR("com.apple.VideoProcessing");
  // 登记只在本进程有效的默认值，每个域都会读到。没有公开，所以录像开始时才去找：没有它时还能用默认的用途录像，预览和拍照不受影响
  void (*register_defaults)(CFDictionaryRef) = (void (*)(CFDictionaryRef))dlsym((void *)-2, "_CFXPreferencesRegisterDefaultValues");
  if (!register_defaults) { link_error("encoder: the defaults cannot be registered"); return false; }
  CFMutableDictionaryRef values = dictionary();
  put(values, key, number(0));
  register_defaults(values);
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
  // 不知道系统会不会对同一个编码器再次开始。每次都从头算，否则上一次放弃了的，这一次一帧也不会送进去。用途是里面的编码器自己记着的，不清
  show(e, "started again");
  *e = (struct encoder){.inner = e->inner, .confirmed = e->confirmed};
  const OSStatus status = class_of(e)->start(e->inner, session, size, attributes);
  if (!status && ready_for_calls()) use(e, CALLS);           // 每次录像都重新试：上一次失败可能只是暂时的
  link_log("encoder: %ux%u in %s, process %d -> %d", (uint32_t)size, (uint32_t)(size >> 32), getprogname(), getpid(), (int)status);
  return status;
}

static OSStatus encode(CMBaseObjectRef object, void *frame, CVPixelBufferRef picture, CMTime at, CMTime duration, CFDictionaryRef options, uint32_t *flags) {
  struct encoder *e = storage(object);
  if (e->over) { e->refused++; return e->over; }
  uint32_t result = 0;
  const uint64_t begin = mach_absolute_time();
  const OSStatus status = class_of(e)->encode(e->inner, frame, picture, at, duration, options, &result);
  const uint64_t took = microseconds(mach_absolute_time() - begin);
  if (flags) *flags = result;
  // 参数在第一帧才生效。用途 1 失败时，后面的帧退回默认的用途：声音和画面差半秒，但能录。
  // 这一帧不再送一次：不知道编码器有没有收下它，送两次可能使它在录像里出现两次。暂时没有输出（NOTHING_YET）不是失败
  // 连退回也被拒绝时，编码器仍停在用途 1 上，再送下去不知道会得到什么，所以结束这一次
  if (status && status != NOTHING_YET && e->confirmed == CALLS && !e->frames) {
    link_error("encoder: usage %d FAILED on the first frame (%d), the frame is lost", CALLS, (int)status);
    if ((e->over = use(e, RECORDINGS))) link_error("encoder: usage %d refused as well (%d), this recording will be EMPTY", RECORDINGS, (int)e->over);
  }
  if (at.timescale) rhythm_add(&e->rhythm, (int64_t)((double)at.value / at.timescale * 1e9));
  e->frames++;
  e->part++;
  e->sum += took;
  if (took > e->most) e->most = took;
  if (status == NOTHING_YET) e->waiting++;
  else if (status) { e->refused++; link_error("encoder: frame refused (%d)", (int)status); }
  if (result & FRAME_DROPPED) e->dropped++;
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
  if (status) link_error("encoder: %s = %s NOT accepted (%d)", name, text, (int)status);
  else link_log("encoder: %s = %s", name, text);
  if (!status && CFEqual(key, CFSTR("EncoderUsage"))) {      // 系统自己选了用途
    int32_t usage = 0;
    if (value && CFGetTypeID(value) == CFNumberGetTypeID()) CFNumberGetValue(value, kCFNumberSInt32Type, &usage);
    e->confirmed = usage;
  }
  return status;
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

static bool register_encoder(void) {
  if (!link_info()->video) { link_log("recording is off (gts7l-camera-video)"); return false; }
  void *library = dlopen("/System/Library/PrivateFrameworks/VideoProcessing.framework/VideoProcessing", 1);
  create_inner = library ? (create_function)dlsym(library, "H264VideoEncoder_CreateInstance") : NULL;
  if (!create_inner) { link_error("the software encoder was not found"); return false; }
  CFMutableDictionaryRef about = dictionary();
  put(about, CFSTR("VTRating"), number(100));
  CFDictionarySetValue(about, CFSTR("VTIsHardwareAccelerated"), kCFBooleanFalse);
  CFDictionarySetValue(about, CFSTR("CMClassImplementationID"), CFSTR("org.t870.h264"));
  const OSStatus status = VTRegisterVideoEncoderWithInfo(AVC, about, create);
  link_error("software H.264 encoder registered (%d)", (int)status);
  CFRelease(about);
  return !status;
}

// 编码失败时 CMCapture 只写日志，录像照样进行，最后得到一个空的文件。所以没有编码器时，在开始那一步就返回错误，应用会马上得知录像失败
// （_captureSession_fileStartRecording 收到错误后发出 DidStopRecording，带着这个错误）
// 只录声音的不需要它，照常进行：那时没有画面的设置。
// 只在本来就编不了的时候才换掉这个函数：录像没有打开，或者软件编码器登记不上。这台平板没有别的视频编码器（见文件开头），所以那时经过 CMCapture 的录像，
// 不论用内置还是外接的镜头，也不论是哪个应用，不拒绝也只会得到空的文件。编码器登记上了就不换，外接镜头照常录
static int (*start_recording)(object, selector, object settings, object video, float rate, const CMTime *stop, const CMTime *after);
static int refuse_recording(object self, selector name, object settings, object video, float rate, const CMTime *stop, const CMTime *after) {
  if (!video) return start_recording(self, name, settings, video, rate, stop, after);
  link_error("recording REFUSED: there is no encoder");
  return CANNOT_RECORD;
}

void encoder_start(void) {
  if (register_encoder()) return;
  if (!replace_method("BWFileCoordinatorNode", "startRecordingWithSettings:videoSettings:maxFrameRate:stopAtPTS:startAfterPTS:", (void *)refuse_recording, (void **)&start_recording))
    link_error("recordings cannot be refused, they will be EMPTY");
}
