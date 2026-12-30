// 系统的 SMMU（0x15000000）里的一张映射表：选一个没人用的 bank，写好并启用。Wi-Fi 和显示各用一张。
// 哪个设备使用它由登记表（SMR 和 S2CR）决定，由调用者修改。整个过程要持有 gts7l_smmu_lock
#pragma once
#include "../Gts7lGpu/GpuStreams.h"
#include "ArmSmmu4KMmio.h"
#include "ArmSmmu4KProgram.h"
#include "Registers.h"

extern "C" void gts7l_smmu_lock(void);     // Gts7lPlatform
extern "C" void gts7l_smmu_unlock(void);

namespace {
constexpr uint64_t smmuBase = 0x15000000;
constexpr uint32_t smmuSize = 0x100000, smmuMatch = 0x800, smmuTarget = 0xc00;   // 登记表的两半，每项一个寄存器
constexpr unsigned smmuBudget = 10000;

// 映射表一直在用，所以对象要一直存在
struct SmmuBank {
  Registers smmu;
  uint32_t entries = 0, smr[128] = {}, s2cr[128] = {};
  uint32_t offset = 0;            // 这个 bank 的寄存器位置
  unsigned number = 0, space = 0;
  ArmSmmu4KMmio mapping = {};
  ArmSmmu4KIo io = {};
  ArmSmmu4KContextConfig context = {};
  ArmSmmu4KProgramResult result = {};
  ArmSmmu4KStatus status = ArmSmmu4KArgument;

  bool readTable() {
    if (!smmu.base && !smmu.adopt(mapPhysical(smmuBase, smmuSize, 0))) return false;
    context.id0 = smmu.read(0x20);
    context.id2 = smmu.read(0x28);
    entries = min(context.id0 & 0xff, 128);
    for (unsigned i = 0; i < entries; i++) { smr[i] = smmu.read(smmuMatch + 4 * i); s2cr[i] = smmu.read(smmuTarget + 4 * i); }
    return true;
  }

  bool program(const ArmSmmu4KConfig *config, const ArmSmmu4KResult *tables, unsigned first, unsigned addressSpace) {
    const uint32_t id1 = smmu.read(0x24), banks = id1 & 0xff, page = id1 >> 31 ? 0x10000 : 0x1000, contexts = page << ((id1 >> 28 & 7) + 1);
    number = first;
    while (number < banks && (gpu_bank_in_use(smr, s2cr, entries, number, -1) || smmu.read(contexts + number * page) & 1)) number++;
    if (number >= banks) return false;
    offset = contexts + number * page;
    mapping = {reinterpret_cast<volatile unsigned char *>(const_cast<uint32_t *>(smmu.base)), smmuSize};
    context.lower = config;
    context.lower_tables = tables;
    context.asid = space = addressSpace;
    status = ArmSmmu4KBindMmio(&mapping, &io);
    if (status == ArmSmmu4KSuccess) status = ArmSmmu4KProgramDisabledContext(&io, number, &context, smmuBudget, &result);
    return status == ArmSmmu4KSuccess;
  }

  // 让登记表的第 entry 项使用这个 bank，match 是它匹配的编号。整张表由平板的固件看管，写入后读回一致才算数，否则恢复原样
  bool attach(unsigned entry, uint32_t match) {
    smmu.write(smmuTarget + 4 * entry, gpu_s2cr(number));
    if (match != smr[entry]) smmu.write(smmuMatch + 4 * entry, match);
    if (smmu.read(smmuMatch + 4 * entry) == match && (smmu.read(smmuTarget + 4 * entry) & (GPU_S2CR_TYPE | 0xff)) == gpu_s2cr(number)) return true;
    detach(entry, match);
    return false;
  }
  void detach(unsigned entry, uint32_t match) {
    if (match != smr[entry]) smmu.write(smmuMatch + 4 * entry, smr[entry]);
    smmu.write(smmuTarget + 4 * entry, s2cr[entry]);
  }

  // 修改过映射之后，让 SMMU 丢掉缓存的旧内容
  bool refresh() { return ArmSmmu4KSyncContextTlb(&io, offset, space, 0, smmuBudget, &result) == ArmSmmu4KSuccess; }

  static constexpr uint32_t faultBits = 0xc00001fe;
  uint32_t fault() const { return smmu.read(offset + 0x58); }
  uint64_t faultAddress() const { return static_cast<uint64_t>(smmu.read(offset + 0x64)) << 32 | smmu.read(offset + 0x60); }
  uint32_t faultReason() const { return smmu.read(offset + 0x68); }
  void clearFault() const { smmu.write(offset + 0x58, faultBits); }
};
}  // namespace
