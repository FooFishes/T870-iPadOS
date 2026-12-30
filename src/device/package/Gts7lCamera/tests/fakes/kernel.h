// 让内核里的相机代码在电脑上运行：run.sh 把它要的头文件都换成这一个。线程和锁是真的，所以先后次序的问题会真的出现；
// 寄存器、SMMU 和供电由 fakes/hardware.h 模仿
#pragma once
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define PAGE_SIZE 16384
#define round_page(n) (((n) + PAGE_SIZE - 1) / PAGE_SIZE * PAGE_SIZE)
#define NSEC_PER_SEC 1000000000ull
#define NSEC_PER_MSEC 1000000ull

typedef int IOReturn, kern_return_t, wait_result_t, integer_t;
typedef uint32_t UInt32, IOOptionBits;
typedef uint64_t IOByteCount;
typedef struct task *task_t;
typedef pthread_t thread_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
enum { KERN_SUCCESS = 0, THREAD_AWAKENED = 0, THREAD_TIMED_OUT = 1, THREAD_UNINT = 0, THREAD_ABORTSAFE = 2 };
enum : int { kIOReturnSuccess = 0, kIOReturnNoMemory = (int)0xe00002bd, kIOReturnNoResources = (int)0xe00002be, kIOReturnBadArgument = (int)0xe00002c2, kIOReturnExclusiveAccess = (int)0xe00002c5,
             kIOReturnUnsupported = (int)0xe00002c7, kIOReturnIOError = (int)0xe00002ca, kIOReturnNotOpen = (int)0xe00002cd, kIOReturnBusy = (int)0xe00002d5,
             kIOReturnTimeout = (int)0xe00002d6, kIOReturnNotReady = (int)0xe00002d8, kIOReturnAborted = (int)0xe00002eb, kIOReturnNotResponding = (int)0xe00002ed };
enum { kIODirectionInOut = 3, kIOMemoryKernelUserShared = 0x10000, kIOMemoryPhysicallyContiguous = 0x10, kIOMapWriteCombineCache = 0x400, kIOMemoryMapperNone = 0x800,
       kIOMemoryIncoherentIOFlush = 1, kIOMapReadOnly = 0x1000 };
static task_t const kernel_task = nullptr;

extern "C" void fake_log(const char *line);
template <class... A> void IOLog(const char *format, A... a) {
  char line[600];
  snprintf(line, sizeof line, format, a...);
  fake_log(line);
}

// 第几次申请会失败，从 1 数起；0 表示都成功
extern std::atomic<int> fail_after;
inline bool fails() { int n = fail_after.load(); return n > 0 && --fail_after == 0; }

// ---- 时间 ----
extern "C" uint64_t mach_absolute_time(void);                               // 单位就是纳秒
inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *out) { *out = t; }
inline void nanoseconds_to_absolutetime(uint64_t t, uint64_t *out) { *out = t; }
constexpr uint32_t kSecondScale = 1000000000, kMillisecondScale = 1000000;
inline void clock_interval_to_deadline(uint32_t n, uint32_t scale, uint64_t *out) { *out = mach_absolute_time() + static_cast<uint64_t>(n) * scale; }
inline void IOSleep(unsigned ms) { usleep(ms * 1000); }
inline void IODelay(unsigned) {}

// ---- 锁和线程 ----
struct IOLock { pthread_mutex_t mutex; pthread_cond_t changed; };
extern std::atomic<int> locks, objects, memories;                           // 还没有释放的数量
inline IOLock *IOLockAlloc() {
  if (fails()) return nullptr;
  locks++;
  auto *l = new IOLock();
  pthread_condattr_t clock;
  pthread_condattr_init(&clock);
  pthread_condattr_setclock(&clock, CLOCK_MONOTONIC);
  pthread_mutex_init(&l->mutex, nullptr);
  pthread_cond_init(&l->changed, &clock);
  return l;
}
inline void IOLockFree(IOLock *l) { locks--; delete l; }
inline void IOLockLock(IOLock *l) { pthread_mutex_lock(&l->mutex); }
inline void IOLockUnlock(IOLock *l) { pthread_mutex_unlock(&l->mutex); }
// 不分是哪一件事，全都唤醒：真正的内核也允许多余的唤醒，所以代码要自己核对
inline void IOLockWakeup(IOLock *l, const volatile void *, bool) { pthread_cond_broadcast(&l->changed); }
inline int IOLockSleepDeadline(IOLock *l, const volatile void *, uint64_t deadline, int) {
  const timespec until = {static_cast<time_t>(deadline / NSEC_PER_SEC), static_cast<long>(deadline % NSEC_PER_SEC)};
  return pthread_cond_timedwait(&l->changed, &l->mutex, &until) ? THREAD_TIMED_OUT : THREAD_AWAKENED;
}
inline int IOLockSleep(IOLock *l, const volatile void *, int) { return pthread_cond_wait(&l->changed, &l->mutex) ? THREAD_TIMED_OUT : THREAD_AWAKENED; }
inline kern_return_t kernel_thread_start(thread_continue_t body, void *context, thread_t *thread) {
  struct Both { thread_continue_t body; void *context; };
  return fails() ? 5 : pthread_create(thread, nullptr, [](void *p) -> void * { auto b = *static_cast<Both *>(p); delete static_cast<Both *>(p); b.body(b.context, 0); return nullptr; },
                                      new Both{body, context});
}
inline void thread_deallocate(thread_t thread) { pthread_detach(thread); }
#define OSIncrementAtomic(p) __atomic_fetch_add(p, 1, __ATOMIC_RELAXED)

// ---- 对象 ----
struct OSObject {
  std::atomic<int> references{1};
  OSObject() { objects++; }
  virtual ~OSObject() { objects--; }
  void retain() { references++; }
  void release() { if (!--references) delete this; }
};
#define OSSafeReleaseNULL(p) do { if (p) (p)->release(); (p) = nullptr; } while (0)
#define OSDeclareDefaultStructors(name) public: name() = default; private:
#define OSDefineMetaClassAndStructors(name, parent)
#define OSTypeAlloc(type) (fails() ? nullptr : new type())
struct OSDictionary : OSObject {};
#define kOSBooleanTrue nullptr
struct IORegistryPlane {};
static IORegistryPlane *const gIODTPlane = nullptr;
struct IORegistryEntry : OSObject {
  static IORegistryEntry *fromPath(const char *, IORegistryPlane *) { return nullptr; }
  virtual bool init() { return !fails(); }
  void setName(const char *) {}
  bool setProperty(const char *, const void *, unsigned = 0) { return true; }
  OSObject *copyProperty(const char *) { return nullptr; }
  bool attachToParent(IORegistryEntry *, IORegistryPlane *) { return true; }
};
struct IOUserClient;
struct IOService : IORegistryEntry {
  static IOService *getResourceService() { static IOService one; return &one; }
  static IOService *registered;                                             // 最近登记的，测试从这里打开它
  bool attach(IOService *) { if (fails()) return false; retain(); return true; }
  void detach(IOService *) { release(); }
  virtual bool start(IOService *) { return !fails(); }
  void registerService() { registered = this; }
  bool terminate() { return true; }
  virtual IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) { return kIOReturnUnsupported; }
};
struct IOMemoryDescriptor : OSObject {};
struct IOBufferMemoryDescriptor : IOMemoryDescriptor {
  uint8_t *data = nullptr;
  IOByteCount length = 0;
  static IOBufferMemoryDescriptor *inTaskWithOptions(task_t, IOOptionBits, uint64_t bytes, uint64_t) {
    if (fails()) return nullptr;
    auto *b = new IOBufferMemoryDescriptor();
    b->data = static_cast<uint8_t *>(calloc(1, bytes));
    b->length = bytes;
    memories++;
    return b;
  }
  ~IOBufferMemoryDescriptor() override { free(data); memories--; }
  void *getBytesNoCopy() { return data; }
  IOByteCount getLength() { return length; }
  void performOperation(IOOptionBits, IOByteCount, IOByteCount) {}
  uint64_t getPhysicalSegment(IOByteCount at, IOByteCount *size, IOOptionBits = 0) { *size = length - at; return reinterpret_cast<uint64_t>(data) + at; }
};
inline void *IOMallocData(size_t n) { return fails() ? nullptr : malloc(n); }
inline void *IOMallocZeroData(size_t n) { return fails() ? nullptr : calloc(1, n); }
inline void IOFreeData(void *p, size_t) { free(p); }

struct IOExternalMethodDispatch;
struct IOExternalMethodArguments {
  const uint64_t *scalarInput; uint32_t scalarInputCount;
  const void *structureInput; uint32_t structureInputSize;
  uint64_t *scalarOutput; uint32_t scalarOutputCount;
  void *structureOutput; uint32_t structureOutputSize;
};
struct IOUserClient : IOService {
  virtual bool initWithTask(task_t, void *, UInt32) { return true; }
  virtual IOReturn clientClose() { return 0; }
  virtual IOReturn clientDied() { return 0; }
  virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) { return kIOReturnUnsupported; }
  virtual IOReturn clientMemoryForType(UInt32, IOOptionBits *, IOMemoryDescriptor **) { return kIOReturnUnsupported; }
};

// 启动参数由测试设定
extern "C" unsigned fake_argument(const char *name);
inline bool PE_parse_boot_argn(const char *name, void *out, int) { const unsigned v = fake_argument(name); if (v) memcpy(out, &v, sizeof v); return v; }
