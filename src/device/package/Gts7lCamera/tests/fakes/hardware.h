// 接收端的寄存器、SMMU、供电和 I2C 的模型，供 SensorCamera.cpp 和 Receiver.cpp 使用。只模仿停止和重新开始时有关的那些行为
#pragma once
#include "kernel.h"

struct Hardware {
  std::recursive_mutex mutex;
  std::map<uint64_t, uint32_t> registers;
  std::vector<std::string> steps;                // 供电、传感器和接收端各做了什么
  bool open_fails = false, bus_fails = false, no_path = false, reset_fails = false, off_fails = false, program_fails = false;
  bool powered = false, writing = false;         // writing：直写通道开着，随时会写内存
  uint64_t frame = 0;                            // 上一帧写完的时间
  uint32_t address[2] = {}; int queued = 0;
  uint32_t match[16] = {}, target[16] = {};      // SMMU 里实际的登记
  bool bank = false;                             // SMMU 里的映射表还是我们写的那张
  int programmed = 0, placed = 0;
  int refuse = 0, refused = 0;                   // 接下来有几次登记被拒绝；一共拒绝过几次
  bool residue = false;                          // 被拒绝之后，编号留在了登记表里，没有恢复
  bool stalled = false;                          // 没有新的画面
  uint32_t fault = 0, returning = 0;             // SMMU 记下的错误；清掉之后马上又出现的
  bool late_thread = false;                      // 新的线程过一会儿才轮到
  void (*supplied)() = nullptr;                  // 传感器通电时顺便做的事：这时登记表已经核对过，接收端还没有开始写
  void step(const std::string &s) { std::lock_guard<std::recursive_mutex> hold(mutex); steps.push_back(s); }
  int count(const char *s) { std::lock_guard<std::recursive_mutex> hold(mutex); int n = 0; for (auto &x : steps) n += x == s; return n; }
};
extern Hardware hardware;

inline void barrier() {}
struct Registers {
  uint64_t base = 0;
  bool adopt(uint64_t address) { base = address; return true; }
  void release() { base = 0; }
  uint32_t read(unsigned offset) const;
  void write(unsigned offset, uint32_t value) const;
};
inline uint64_t mapPhysical(uint64_t address, uint64_t, IOOptionBits = 0) { return address; }

#define GPU_SMR_VALID (1u << 31)
#define GPU_S2CR_TYPE (3u << 16)
inline uint32_t gpu_smr(uint16_t id, uint16_t mask) { return GPU_SMR_VALID | static_cast<uint32_t>(mask) << 16 | id; }
inline uint32_t gpu_s2cr(unsigned bank) { return bank & 0xff; }
inline int gpu_smr_overlaps(uint32_t smr, uint16_t id, uint16_t mask) {
  return smr & GPU_SMR_VALID && !(((smr & 0x7fff) ^ id) & ~((smr >> 16 & 0x7fff) | mask) & 0x7fff);
}
inline void gts7l_smmu_lock() {}
inline void gts7l_smmu_unlock() {}
enum { ArmSmmu4KRead = 1, ArmSmmu4KWrite = 2 };
enum ArmSmmu4KStatus { ArmSmmu4KSuccess = 0, ArmSmmu4KStateMismatch = 7, ArmSmmu4KFault = 11 };
struct ArmSmmu4KConfig { unsigned input, output; uint64_t tables; size_t budget; };
struct ArmSmmu4KRange { uint64_t bus, physical, bytes; unsigned access, writeback, share; };
struct ArmSmmu4KResult { size_t table_pages; };
struct ArmSmmu4KProgramResult { uint32_t phase, fault_status; struct { uint32_t sctlr, tcr; unsigned long long ttbr0; } readback; };
inline ArmSmmu4KStatus ArmSmmu4KBuild(const ArmSmmu4KConfig *, const ArmSmmu4KRange *, size_t, uint64_t *, size_t, ArmSmmu4KResult *) { return ArmSmmu4KSuccess; }
struct ArmSmmu4KIo {};
struct ArmSmmu4KContextConfig {};
inline ArmSmmu4KStatus ArmSmmu4KObserveOwnedContext(const ArmSmmu4KIo *, unsigned, const ArmSmmu4KContextConfig *, ArmSmmu4KProgramResult *) {
  std::lock_guard<std::recursive_mutex> hold(hardware.mutex);
  return hardware.bank ? ArmSmmu4KSuccess : ArmSmmu4KStateMismatch;
}
constexpr uint32_t smmuMatch = 0x800, smmuTarget = 0xc00;
struct SmmuBank {
  static constexpr uint32_t faultBits = 0xc00001fe;
  struct { uint32_t read(unsigned at) const { std::lock_guard<std::recursive_mutex> hold(hardware.mutex); return at >= smmuTarget ? hardware.target[(at - smmuTarget) / 4] : at >= smmuMatch ? hardware.match[(at - smmuMatch) / 4] : 0; } } smmu;
  uint32_t entries = 16, smr[128] = {}, s2cr[128] = {};
  unsigned number = 0;
  ArmSmmu4KIo io;
  ArmSmmu4KContextConfig context;
  ArmSmmu4KProgramResult result = {};
  ArmSmmu4KStatus status = ArmSmmu4KSuccess;
  bool readTable() { std::lock_guard<std::recursive_mutex> hold(hardware.mutex); for (unsigned i = 0; i < 16; i++) { smr[i] = hardware.match[i]; s2cr[i] = hardware.target[i]; } return true; }
  bool program(const ArmSmmu4KConfig *, const ArmSmmu4KResult *, unsigned first, unsigned) { std::lock_guard<std::recursive_mutex> hold(hardware.mutex); number = first; hardware.programmed++; return hardware.bank = !hardware.program_fails; }
  bool attach(unsigned entry, uint32_t match) {
    std::lock_guard<std::recursive_mutex> hold(hardware.mutex);
    if (hardware.refuse) {
      hardware.refuse--; hardware.refused++;
      if (hardware.residue) hardware.match[entry] = match;
      return false;
    }
    hardware.match[entry] = match; hardware.target[entry] = gpu_s2cr(number); hardware.placed++;
    return true;
  }
  uint32_t fault() const { std::lock_guard<std::recursive_mutex> hold(hardware.mutex); return hardware.fault; }
  uint64_t faultAddress() const { return 0; }
  uint32_t faultReason() const { return 0; }
  void clearFault() const { std::lock_guard<std::recursive_mutex> hold(hardware.mutex); hardware.fault = (hardware.fault & ~faultBits) | hardware.returning; }
};
