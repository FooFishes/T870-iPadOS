// 访问外设寄存器和设备树节点的小工具，供本机的各个驱动使用
#pragma once
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>

namespace {
inline void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }

struct Registers {
  IOMemoryMap *map = nullptr;
  volatile uint32_t *base = nullptr;
  bool adopt(IOMemoryMap *m) {
    map = m;
    base = m ? reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress()) : nullptr;
    return base != nullptr;
  }
  uint32_t read(unsigned offset) const { return base[offset / 4]; }
  void write(unsigned offset, uint32_t value) const { base[offset / 4] = value; barrier(); }
  void release() { OSSafeReleaseNULL(map); base = nullptr; }
};

inline IOMemoryMap *mapPhysical(uint64_t address, uint64_t size, IOOptionBits options = kIOMapReadOnly) {
  IODeviceMemory *memory = IODeviceMemory::withRange(address, size);
  if (!memory) return nullptr;
  IOMemoryMap *map = memory->map(kIOMapInhibitCache | options);
  memory->release();
  return map;
}

inline bool isCompatible(IOService *provider, const char *wanted) {
  OSData *data = OSDynamicCast(OSData, provider->getProperty("compatible"));
  if (!data) return false;
  auto *text = static_cast<const char *>(data->getBytesNoCopy());
  size_t length = data->getLength(), size = strlen(wanted) + 1;
  for (size_t at = 0; at + size <= length; at += strnlen(text + at, length - at) + 1)
    if (!memcmp(text + at, wanted, size)) return true;
  return false;
}

// 模拟器和其他芯片没有这些寄存器，访问会使内核停止。与存储驱动一样，以设备树里 UFS 控制器的型号为准
inline bool isThisChip() {
  OSDictionary *matching = IOService::nameMatching("ufshc");
  IOService *node = matching ? IOService::waitForMatchingService(matching, 2 * NSEC_PER_SEC) : nullptr;
  OSSafeReleaseNULL(matching);
  bool ok = node && isCompatible(node, "qcom,sm8250-ufshc");
  OSSafeReleaseNULL(node);
  return ok;
}
}  // namespace
