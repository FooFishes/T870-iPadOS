// 代替 Common/SmmuBank.h，编译 DisplayMemory.cpp 用。模拟的 SMMU 一直按最近一次同步成功时的映射表取数，见 scanout_test.cpp
#pragma once
#include "ArmSmmu4K.h"
#include "KernelFake.h"

extern "C" void gts7l_smmu_lock(void);
extern "C" void gts7l_smmu_unlock(void);
bool smmuRefresh();
inline void barrier() {}
inline bool gpu_smr_overlaps(uint32_t entry, uint32_t stream, uint32_t) { return entry == stream; }
constexpr uint32_t smmuTarget = 0xc00;

struct SmmuBank {
  struct { uint32_t read(unsigned) const { return 0; } } smmu;
  uint32_t entries = 1, smr[128] = {0x820}, s2cr[128] = {};
  unsigned number = 16;
  int status = 0;
  struct { unsigned phase, poll_reads; struct { uint32_t sctlr; unsigned long long ttbr0; } readback; } result = {};
  bool readTable() { return true; }
  bool program(const ArmSmmu4KConfig *, const ArmSmmu4KResult *, unsigned, unsigned) { return smmuRefresh(); }
  bool attach(unsigned, uint32_t) { return true; }
  void detach(unsigned, uint32_t) {}
  bool refresh() { return smmuRefresh(); }
  static constexpr uint32_t faultBits = 0xc00001fe;
  uint32_t fault() const { return 0; }
  unsigned long long faultAddress() const { return 0; }
  uint32_t faultReason() const { return 0; }
  void clearFault() const {}
};
