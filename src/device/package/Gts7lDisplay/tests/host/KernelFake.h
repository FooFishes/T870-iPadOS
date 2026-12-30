// 只供 scanout_test.cpp 使用：代替内核头文件里 Scanout.cpp 和 DisplayMemory.cpp 用到的类型和函数。时间由测试推进
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>

typedef int IOReturn;
typedef uint32_t IOOptionBits;
typedef uint64_t IOByteCount;
typedef void *task_t;
typedef int kern_return_t, wait_result_t;
typedef struct Thread *thread_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
enum : int { KERN_SUCCESS = 0, kIOReturnSuccess = 0, kIOReturnTimeout = -8, kIOReturnBadArgument = -4 };
enum : uint32_t { kIOMapReadOnly = 1, kIOMapInhibitCache = 2, kIODirectionInOut = 3, kIOMemoryPhysicallyContiguous = 16, kIOMapWriteCombineCache = 1024, kIOMemoryMapperNone = 2048 };
constexpr uint32_t PAGE_SIZE = 16384;
constexpr task_t kernel_task = nullptr;
enum { THREAD_UNINT, THREAD_AWAKENED, THREAD_TIMED_OUT };
enum : uint32_t { kMicrosecondScale = 1000 };
constexpr uint64_t NSEC_PER_SEC = 1000000000;
constexpr thread_continue_t THREAD_CONTINUE_NULL = nullptr;
inline uint32_t min(uint32_t a, uint32_t b) { return a < b ? a : b; }
inline uint64_t round_page_64(uint64_t bytes) { return (bytes + 16383) & ~16383ull; }

struct OSObject { void release() {} void retain() {} };
#define OSSafeReleaseNULL(object) do { if (object) (object)->release(); (object) = nullptr; } while (0)
#define OSDynamicCast(type, object) static_cast<type *>(object)
struct OSData : OSObject { const void *getBytesNoCopy() { return "qcom,sm8250-ufshc"; } size_t getLength() { return 18; } };
struct OSDictionary : OSObject {};
struct IOMemoryMap : OSObject { uint64_t getVirtualAddress(); };
// 只计数：wired 是固定了几次，为 0 时内存就可能还给系统
struct IOMemoryDescriptor : OSObject {
  int wired = 0, held = 0;
  IOReturn prepare() { wired++; return kIOReturnSuccess; }
  IOReturn complete() { wired--; return kIOReturnSuccess; }
  void retain() { held++; }
  void release() { held--; }
};
struct IOBufferMemoryDescriptor : IOMemoryDescriptor {
  static IOBufferMemoryDescriptor *inTaskWithOptions(task_t, IOOptionBits, uint64_t, uint64_t);
  uint64_t getPhysicalSegment(uint64_t, IOByteCount *, uint32_t);
  void *getBytesNoCopy();
};
struct IODeviceMemory : IOMemoryDescriptor { static IODeviceMemory *withRange(uint64_t, uint64_t); IOMemoryMap *map(IOOptionBits); };
struct IOService : OSObject {
  static OSDictionary *nameMatching(const char *);
  static IOService *waitForMatchingService(OSDictionary *, uint64_t);
  OSObject *getProperty(const char *);
};

struct IOLock { bool held; };
IOLock *IOLockAlloc();
void IOLockLock(IOLock *);
void IOLockUnlock(IOLock *);
int IOLockSleepDeadline(IOLock *, void *, uint64_t, int);
void IOLockWakeup(IOLock *, void *, bool);
void IOLog(const char *, ...);
void IODelay(unsigned);
void IOSleep(unsigned);
uint64_t mach_absolute_time();
void absolutetime_to_nanoseconds(uint64_t, uint64_t *);
void nanoseconds_to_absolutetime(uint64_t, uint64_t *);
void clock_interval_to_deadline(uint32_t, uint32_t, uint64_t *);
void clock_delay_until(uint64_t);
bool PE_parse_boot_argn(const char *, void *, int);
void assert_wait(void *, int);
void clear_wait(thread_t, int);
void thread_block(thread_continue_t);
void thread_wakeup(void *);
thread_t current_thread();
kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
void thread_deallocate(thread_t);
