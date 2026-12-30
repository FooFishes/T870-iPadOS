// 只供 gpu_service_test.cpp 使用：代替内核和上游组件里 GpuService.cpp 用到的类型。公共组件只留下它要求驱动遵守的部分
#pragma once
#include <IOKit/IOLib.h>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include <sys/mman.h>
#include "NativeAdrenoRing.h"

typedef int OSReturn;
typedef uint32_t IOOptionBits;
typedef int SInt32;
enum : int { kOSReturnSuccess = 0, kIOReturnInvalid = -1 };
enum : uint32_t { kIOMapReadOnly = 1, kIOMapInhibitCache = 2 };
constexpr uint64_t NSEC_PER_SEC = 1000000000;
void IOSleep(unsigned);
void IOLog(const char *, ...);
uint64_t mach_absolute_time();
void absolutetime_to_nanoseconds(uint64_t, uint64_t *);
bool PE_parse_boot_argn(const char *, void *, int);

struct OSObject { virtual ~OSObject() {} void release() {} void retain() {} };
#define OSSafeReleaseNULL(object) do { if (object) (object)->release(); (object) = nullptr; } while (0)
#define OSDynamicCast(type, object) static_cast<type *>(nullptr)
struct OSData : OSObject { const void *getBytesNoCopy() { return nullptr; } size_t getLength() { return 0; } };
struct OSSymbol : OSObject { static const OSSymbol *withCString(const char *) { return nullptr; } void release() const {} };
struct OSMetaClass { unsigned getClassSize() const { return 0; } static const OSMetaClass *getMetaClassWithName(const OSSymbol *) { return nullptr; } };
struct OSString : OSObject { static OSString *withCString(const char *) { return nullptr; } };
struct OSDictionary : OSObject { static OSDictionary *withCapacity(unsigned) { return nullptr; } bool setObject(const char *, OSObject *) { return true; } };
struct IOMemoryMap : OSObject { uint64_t getVirtualAddress() { return 0; } };
struct IODeviceMemory : OSObject { static IODeviceMemory *withRange(uint64_t, uint64_t) { return nullptr; } IOMemoryMap *map(uint32_t) { return nullptr; } };
struct IOService : OSObject {
  static OSDictionary *nameMatching(const char *) { return nullptr; }
  static IOService *waitForMatchingService(OSDictionary *, uint64_t) { return nullptr; }
  OSObject *getProperty(const char *) { return nullptr; }
  bool init(OSDictionary *) { return true; }
  bool attach(IOService *) { return true; }
  bool start(IOService *) { return true; }
  void detach(IOService *) {}
  void registerService() {}
};

// ---- 公共组件 ----

enum : uint64_t { GpuSqeIova = 0x1100000, GpuRingIova = 0x1200000, GpuMemptrsIova = 0x1300000, GpuPwrupIova = 0x1301000, GpuScratchIova = 0x1302000,
                  GpuClientVaStart = 0x100000000 };
enum : uint32_t { GpuSqeBytes = 0x10000, GpuRingBytes = 0x8000, GpuPageBytes = 4096 };
enum : unsigned { ArmSmmu4KRead = 1, ArmSmmu4KWrite = 2 };
enum : uint32_t { NativeAdrenoDeviceClientIova = 1 };

// 每块内存占用自己的页，测试才能把它设为不可访问，查出不该有的读写
template <class T> struct PageAllocator {
  typedef T value_type;
  T *allocate(size_t n) {
    void *p = mmap(nullptr, n * sizeof(T), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) throw std::bad_alloc();
    return static_cast<T *>(p);
  }
  void deallocate(T *p, size_t n) { munmap(p, n * sizeof(T)); }
  bool operator==(const PageAllocator &) const { return true; }
  bool operator!=(const PageAllocator &) const { return false; }
};

// 记下每块内存的去向。析构不会取消映射，与真的一样：所以还在映射中的对象不能放在栈上
struct NativeAdrenoMemory {
  std::vector<uint32_t, PageAllocator<uint32_t>> words;
  bool held = false;
  IOReturn allocate(size_t bytes, unsigned, bool, size_t) { if (held) return kIOReturnBusy; words = decltype(words)(bytes / 4, 0); held = true; return 0; }
  IOReturn release() { held = false; return 0; }
  volatile void *mapping() { return words.data(); }
};
struct NativeAdrenoVm {
  std::map<uint64_t, NativeAdrenoMemory *> mapped;
  unsigned unmapped = 0;
  bool stuck = false;              // 解除映射总是失败
  IOReturn map(NativeAdrenoMemory *memory, size_t, uint64_t iova, unsigned, bool, unsigned, uint64_t *handle) {
    if (mapped.count(iova)) return kIOReturnBusy;
    mapped[iova] = memory;
    *handle = iova;
    return 0;
  }
  IOReturn unmap(uint64_t handle);
};
struct NativeAdrenoGpuContext {
  NativeAdrenoMemory buffers[5];
  NativeAdrenoMemory &buffer(unsigned i) { return buffers[i]; }
};
struct NativeAdrenoGmuContextReport {
  unsigned step, program_status, program_phase, route_status, route_phase, routes_verified, output_bits;
  struct { uint32_t tcr; unsigned long long ttbr0; } image;
};
IOReturn NativeAdrenoGpuContextBringup(volatile uint8_t *, size_t, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void *, NativeAdrenoGmuContextReport *);
unsigned NativeAdrenoGpuContextInputBits();
NativeAdrenoGpuContext *NativeAdrenoGpuContextObject();
NativeAdrenoVm *NativeAdrenoGpuContextVm();
typedef IOReturn (*NativeAdrenoRestart)(void *, NativeAdrenoRing *, uint32_t);
struct NativeAdrenoSubmit { IOReturn attach(NativeAdrenoVm *, NativeAdrenoRing *) { return 0; } };
struct NativeAdrenoTimeIo { void *cookie; int (*read)(void *, uint32_t, uint32_t *); };
enum { NativeAdrenoTimeCp };
struct NativeAdrenoTimer { IOReturn attach(const NativeAdrenoTimeIo *, int) { return 0; } };
struct NativeAdrenoAbiDeviceInfo {
  uint32_t chip_id, gmem_bytes, highest_bank_bit, ubwc_swizzle, macrotile_mode, ubwc_version, flags;
  uint64_t gmem_base, uche_trap_base, va_start, va_size;
};
