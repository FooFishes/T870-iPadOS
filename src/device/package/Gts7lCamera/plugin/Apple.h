// 插件用到的系统接口。没有苹果的开发包，所以只把需要的几十个函数在这里声明一遍，链接时由 build.py 生成对应的符号表。
// 结构和编号来自苹果公开的头文件（CMBaseObject.h、CMTime.h、CVPixelBuffer.h）；
// FigCapture 开头的几个没有公开，来自对 CMCapture 的反汇编
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int32_t OSStatus;
typedef unsigned char Boolean;
typedef long CFIndex;
typedef const void *CFTypeRef;
typedef const struct __CFString *CFStringRef;
typedef const struct __CFAllocator *CFAllocatorRef;
typedef const struct __CFDictionary *CFDictionaryRef;
typedef struct __CFDictionary *CFMutableDictionaryRef;
typedef const struct __CFArray *CFArrayRef;
typedef struct __CFArray *CFMutableArrayRef;
typedef const struct __CFNumber *CFNumberRef;
typedef const struct __CFBoolean *CFBooleanRef;
typedef struct { double x, y, width, height; } CGRect;

typedef struct { int64_t value; int32_t timescale; uint32_t flags; int64_t epoch; } CMTime;
typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef const struct opaqueCMFormatDescription *CMFormatDescriptionRef;
typedef struct opaqueCMSampleBuffer *CMSampleBufferRef;
typedef struct OpaqueCMClock *CMClockRef;
typedef struct __CVBuffer *CVPixelBufferRef;
typedef struct __CVPixelBufferPool *CVPixelBufferPoolRef;

#define CFSTR(text) ((CFStringRef)__builtin___CFStringMakeConstantString(text))
enum { kCFNumberSInt32Type = 3, kCFNumberDoubleType = 13, kCFStringEncodingUTF8 = 0x08000100 };

extern const CFAllocatorRef kCFAllocatorDefault;
extern const CFBooleanRef kCFBooleanTrue, kCFBooleanFalse;
extern const CFTypeRef kCFNull;
// 六项依次是版本、保留、释放、描述、比较、散列
extern const struct CFCallBacks { long opaque[6]; } kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks, kCFTypeArrayCallBacks;
CFTypeRef CFRetain(CFTypeRef);
void CFRelease(CFTypeRef);
Boolean CFEqual(CFTypeRef, CFTypeRef);
unsigned long CFGetTypeID(CFTypeRef);
unsigned long CFHash(CFTypeRef);
CFStringRef CFCopyDescription(CFTypeRef);
Boolean CFStringGetCString(CFStringRef, char *, CFIndex, uint32_t);
Boolean CFStringHasPrefix(CFStringRef, CFStringRef prefix);
unsigned long CFDictionaryGetTypeID(void);
unsigned long CFStringGetTypeID(void);
CFMutableDictionaryRef CFDictionaryCreateMutable(CFAllocatorRef, CFIndex, const struct CFCallBacks *, const struct CFCallBacks *);
CFMutableDictionaryRef CFDictionaryCreateMutableCopy(CFAllocatorRef, CFIndex, CFDictionaryRef);
CFDictionaryRef CFDictionaryCreateCopy(CFAllocatorRef, CFDictionaryRef);
CFTypeRef CFDictionaryGetValue(CFDictionaryRef, const void *);
void CFDictionarySetValue(CFMutableDictionaryRef, const void *, const void *);
void CFDictionaryRemoveValue(CFMutableDictionaryRef, const void *);
void CFDictionaryApplyFunction(CFDictionaryRef, void (*)(const void *, const void *, void *), void *);
CFMutableArrayRef CFArrayCreateMutable(CFAllocatorRef, CFIndex, const struct CFCallBacks *);
void CFArrayAppendValue(CFMutableArrayRef, const void *);
CFIndex CFArrayGetCount(CFArrayRef);
CFTypeRef CFArrayGetValueAtIndex(CFArrayRef, CFIndex);
CFNumberRef CFNumberCreate(CFAllocatorRef, CFIndex, const void *);
CFIndex CFPreferencesGetAppIntegerValue(CFStringRef key, CFStringRef domain, Boolean *found);
Boolean CFNumberGetValue(CFNumberRef, CFIndex, void *);
Boolean CFBooleanGetValue(CFBooleanRef);
unsigned long CFNumberGetTypeID(void);
unsigned long CFBooleanGetTypeID(void);

CFDictionaryRef CGRectCreateDictionaryRepresentation(CGRect);
Boolean CGRectMakeWithDictionaryRepresentation(CFDictionaryRef, CGRect *);

// CMBaseObject：CoreMedia 的对象约定。版本号之后的保留项填 0
typedef struct {
  uintptr_t version;
  size_t storage;
  Boolean (*equal)(CMBaseObjectRef, CMBaseObjectRef);
  OSStatus (*invalidate)(CMBaseObjectRef);
  void (*finalize)(CMBaseObjectRef);
  CFStringRef (*describe)(CMBaseObjectRef);
  OSStatus (*copy)(CMBaseObjectRef, CFStringRef key, CFAllocatorRef, void *value);
  OSStatus (*set)(CMBaseObjectRef, CFStringRef key, CFTypeRef value);
  OSStatus (*barrier)(CMBaseObjectRef);
  const void *protocols;
} CMBaseClass;
typedef struct { const void *reserved; const CMBaseClass *base; const void *derived; } CMBaseVTable;
enum { kCMBaseObjectError_ParamErr = -12780, kCMBaseObjectError_ValueNotAvailable = -12783, kCMBaseObjectError_PropertyNotFound = -12784,
       kCMBaseObjectError_AllocationFailed = -12786 };
typedef struct {
  uintptr_t version;
  const void *reserved;
  OSStatus (*request)(CMBaseObjectRef, CFArrayRef streams, CFTypeRef);
  OSStatus (*relinquish)(CMBaseObjectRef, CFArrayRef streams, CFTypeRef);
} FigCaptureDeviceClass;
typedef struct {
  uintptr_t version;
  OSStatus (*start)(CMBaseObjectRef);
  OSStatus (*stop)(CMBaseObjectRef);
  OSStatus (*attach)(CMBaseObjectRef, CMSampleBufferRef, CFTypeRef options);
} FigCaptureStreamClass;
OSStatus CMDerivedObjectCreate(CFAllocatorRef, const CMBaseVTable *, unsigned long classID, CMBaseObjectRef *);
void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef);
const CMBaseVTable *CMBaseObjectGetVTable(CMBaseObjectRef);
unsigned long FigCaptureDeviceGetClassID(void);
unsigned long FigCaptureStreamGetClassID(void);

CMClockRef CMClockGetHostTimeClock(void);
CMTime CMClockGetTime(CMClockRef);
CMTime CMClockMakeHostTimeFromSystemUnits(uint64_t);
CMTime CMTimeMakeFromDictionary(CFDictionaryRef);
void CMSetAttachment(CFTypeRef target, CFStringRef key, CFTypeRef value, uint32_t mode);
enum { kCMAttachmentMode_ShouldNotPropagate = 0, kCMAttachmentMode_ShouldPropagate = 1 };
OSStatus CMVideoFormatDescriptionCreate(CFAllocatorRef, uint32_t type, int32_t width, int32_t height, CFDictionaryRef, CMFormatDescriptionRef *);
CFTypeRef CMSampleBufferGetImageBuffer(CMSampleBufferRef);
CFTypeRef CMSampleBufferGetDataBuffer(CMSampleBufferRef);
CMTime CMSampleBufferGetPresentationTimeStamp(CMSampleBufferRef);
CMTime CMSampleBufferGetDuration(CMSampleBufferRef);
CFIndex CMSampleBufferGetNumSamples(CMSampleBufferRef);
size_t CMSampleBufferGetTotalSampleSize(CMSampleBufferRef);
CMFormatDescriptionRef CMSampleBufferGetFormatDescription(CMSampleBufferRef);
uint32_t CMFormatDescriptionGetMediaType(CMFormatDescriptionRef);
typedef struct { double rate; uint32_t format, flags, packet_bytes, packet_frames, frame_bytes, channels, bits, reserved; } AudioStreamBasicDescription;
const AudioStreamBasicDescription *CMAudioFormatDescriptionGetStreamBasicDescription(CMFormatDescriptionRef);
CFTypeRef CMGetAttachment(CFTypeRef target, CFStringRef key, uint32_t *mode);      // 不增加引用

typedef const struct __IOSurface *IOSurfaceRef;
enum { kIOSurfaceLockReadOnly = 1 };
unsigned long IOSurfaceGetTypeID(void);
size_t IOSurfaceGetAllocSize(IOSurfaceRef);
void *IOSurfaceGetBaseAddress(IOSurfaceRef);
int IOSurfaceLock(IOSurfaceRef, uint32_t options, uint32_t *seed);
int IOSurfaceUnlock(IOSurfaceRef, uint32_t options, uint32_t *seed);

extern const CFStringRef kCVPixelBufferWidthKey, kCVPixelBufferHeightKey, kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferIOSurfacePropertiesKey;
extern const CFStringRef kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVImageBufferColorPrimariesKey,
    kCVImageBufferColorPrimaries_ITU_R_709_2, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2;
int32_t CVPixelBufferPoolCreate(CFAllocatorRef, CFDictionaryRef, CFDictionaryRef, CVPixelBufferPoolRef *);
int32_t CVPixelBufferPoolCreatePixelBuffer(CFAllocatorRef, CVPixelBufferPoolRef, CVPixelBufferRef *);
int32_t CVPixelBufferLockBaseAddress(CVPixelBufferRef, uint64_t);
int32_t CVPixelBufferUnlockBaseAddress(CVPixelBufferRef, uint64_t);
void *CVPixelBufferGetBaseAddress(CVPixelBufferRef);
size_t CVPixelBufferGetBytesPerRow(CVPixelBufferRef);
void *CVPixelBufferGetBaseAddressOfPlane(CVPixelBufferRef, size_t);
size_t CVPixelBufferGetBytesPerRowOfPlane(CVPixelBufferRef, size_t);
size_t CVPixelBufferGetWidth(CVPixelBufferRef);
size_t CVPixelBufferGetHeight(CVPixelBufferRef);
uint32_t CVPixelBufferGetPixelFormatType(CVPixelBufferRef);
void CVBufferSetAttachment(CVPixelBufferRef, CFStringRef, CFTypeRef, uint32_t mode);
CFTypeRef CVBufferCopyAttachment(CVPixelBufferRef, CFStringRef, uint32_t *mode);

// VideoToolbox 登记编码器的接口，没有公开
unsigned long VTVideoEncoderGetClassID(void);
OSStatus VTRegisterVideoEncoderWithInfo(uint32_t codec, CFDictionaryRef about, OSStatus (*create)(uint32_t codec, CFAllocatorRef, CMBaseObjectRef *));

typedef uint32_t io_object_t;
CFMutableDictionaryRef IOServiceMatching(const char *);
io_object_t IOServiceGetMatchingService(uint32_t port, CFDictionaryRef);
int IOServiceOpen(io_object_t, uint32_t task, uint32_t type, uint32_t *connection);
int IOServiceClose(uint32_t);
int IOObjectRelease(io_object_t);
io_object_t IORegistryEntryFromPath(uint32_t port, const char *);
CFTypeRef IORegistryEntryCreateCFProperty(io_object_t, CFStringRef, CFAllocatorRef, uint32_t options);
int IOConnectCallMethod(uint32_t, uint32_t selector, const uint64_t *in, uint32_t inCount, const void *inData, size_t inBytes,
                        uint64_t *out, uint32_t *outCount, void *outData, size_t *outBytes);
int IOConnectMapMemory64(uint32_t, uint32_t type, uint32_t task, uint64_t *address, uint64_t *size, uint32_t options);
extern uint32_t mach_task_self_;

typedef struct { long signature; char opaque[56]; } pthread_mutex_t;
typedef struct _opaque_pthread_t *pthread_t;
#define PTHREAD_MUTEX_INITIALIZER {0x32AAABA7, {0}}
int pthread_mutex_init(pthread_mutex_t *, const void *);
int pthread_mutex_lock(pthread_mutex_t *);
int pthread_mutex_unlock(pthread_mutex_t *);
int pthread_mutex_destroy(pthread_mutex_t *);
typedef struct { long signature; char opaque[40]; } pthread_cond_t;
int pthread_cond_init(pthread_cond_t *, const void *);
int pthread_cond_wait(pthread_cond_t *, pthread_mutex_t *);
int pthread_cond_broadcast(pthread_cond_t *);
int pthread_cond_destroy(pthread_cond_t *);
int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **);
int pthread_detach(pthread_t);
pthread_t pthread_self(void);
int pthread_equal(pthread_t, pthread_t);
int pthread_setname_np(const char *);
int pthread_set_qos_class_self_np(unsigned, int);
void *malloc(size_t);
void *calloc(size_t, size_t);
void free(void *);
void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
int snprintf(char *, size_t, const char *, ...) __attribute__((format(printf, 3, 4)));
int vsnprintf(char *, size_t, const char *, __builtin_va_list);
void *dlopen(const char *, int);
void *dlsym(void *, const char *);
int getpid(void);
const char *getprogname(void);
uint64_t mach_absolute_time(void);
struct timebase { uint32_t numer, denom; };
int mach_timebase_info(struct timebase *);
// 平板的计时器是 19.2 MHz，苹果的设备是 24 MHz，所以每次都问系统
static inline uint64_t nanoseconds(uint64_t ticks) {
  struct timebase t = {1, 1};
  mach_timebase_info(&t);
  return ticks * t.numer / t.denom;
}
static inline uint64_t microseconds(uint64_t ticks) { return nanoseconds(ticks) / 1000; }
