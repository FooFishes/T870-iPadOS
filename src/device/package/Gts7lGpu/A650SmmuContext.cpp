// SPDX-License-Identifier: MIT
// 图形核心的 SMMU 上下文。实现上游 drivers/Adreno740 的 NativeAdrenoSmmuContext 接口，取代只适用于 A740 的那一份。
// 两处不同：A650 的 SMMU 不与 CPU 缓存保持一致，页表要按“不经过缓存”读取（设备树里没有 dma-coherent）；
// GPU 发出的编号是 0 和 1，各自可能带上 0x400 这一位（设备树写作 0x0、掩码 0x401），公共组件只接受逐个登记的编号，
// 所以每个编号登记两次：带和不带 0x400。
#include "NativeAdrenoSmmuContext.h"

namespace { enum : unsigned { StreamVariant = 0x400, MaxRoutes = 4 }; }

IOReturn NativeAdrenoSmmuContext::prepare(NativeAdrenoTablePages *tables, unsigned upper, uint64_t iova, uint64_t bytes, size_t leaf_budget,
                                          unsigned bank, unsigned asid, unsigned poll_budget, unsigned output_bits, unsigned input_bits) {
  if (prepared_ || poisoned_) return kIOReturnBusy;
  if (!tables || upper > 1 || !bytes || (iova & 4095) || !leaf_budget || input_bits < 32 || input_bits > 48 || bank > 63 || asid > 0xffff ||
      !poll_budget || poll_budget > 4096)
    return kIOReturnBadArgument;
  IOReturn status = NativeAdrenoPrepareSmmuMemory(tables, input_bits, output_bits, iova, bytes, upper, leaf_budget, &arena_, &state_, &visibility_);
  if (status) return status == kIOReturnNoResources ? status : kIOReturnBadArgument;
  config_ = {};
  (upper ? config_.upper : config_.lower) = &arena_.config;
  (upper ? config_.upper_tables : config_.lower_tables) = &state_.tables;
  config_.asid = asid;
  config_.coherent_walk = 0;
  config_.stall_on_fault = 0;
  config_.continue_after_fault = 1;
  tables_ = tables;
  bank_ = bank;
  poll_budget_ = poll_budget;
  prepared_ = true;
  return kIOReturnSuccess;
}

IOReturn NativeAdrenoSmmuContext::program(const ArmSmmu4KIo *io) {
  if (!prepared_ || programmed_ || poisoned_ || !io) return kIOReturnBadArgument;
  program_status_ = ArmSmmu4KProgramDisabledContext(io, bank_, &config_, poll_budget_, &program_);
  if (program_status_ != ArmSmmu4KSuccess) { poisoned_ = true; return kIOReturnIOError; }
  io_ = *io;
  programmed_ = true;
  return kIOReturnSuccess;
}

// 带 0x400 的编号用调用者给的位置之后的那几个位置
IOReturn NativeAdrenoSmmuContext::attach(const ArmSmmu4KStream *routes, size_t count) {
  if (!programmed_ || attached_ || poisoned_ || !routes || !count || count > MaxRoutes) return kIOReturnBadArgument;
  ArmSmmu4KStream all[2 * MaxRoutes];
  for (size_t i = 0; i < count; i++) {
    all[i] = routes[i];
    all[count + i] = {routes[i].slot + static_cast<unsigned>(count), static_cast<uint16_t>(routes[i].sid | StreamVariant)};
  }
  attach_status_ = ArmSmmu4KAttachStreams(&io_, &streams_, all, static_cast<unsigned>(2 * count), bank_, &config_, &routes_);
  if (attach_status_ != ArmSmmu4KSuccess) { poisoned_ = true; return kIOReturnIOError; }
  attached_ = true;
  return kIOReturnSuccess;
}

IOReturn NativeAdrenoSmmuContext::observe() const {
  ArmSmmu4KProgramResult result{};
  if (!programmed_ || poisoned_) return kIOReturnBadArgument;
  return ArmSmmu4KObserveOwnedContext(&io_, bank_, &config_, &result) == ArmSmmu4KSuccess ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn NativeAdrenoSmmuContext::disable() {
  ArmSmmu4KProgramResult result{};
  if (!attached_ || poisoned_) return kIOReturnBadArgument;
  if (ArmSmmu4KDisableOwnedContext(&io_, bank_, &config_, poll_budget_, &result) != ArmSmmu4KSuccess) { poisoned_ = true; return kIOReturnIOError; }
  attached_ = programmed_ = false;
  return kIOReturnSuccess;
}
