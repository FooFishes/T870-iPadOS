// SPDX-License-Identifier: MIT
// Adreno 6xx 的环形缓冲区。实现上游 drivers/Adreno740 的 NativeAdrenoRing 接口，供它的提交层和用户接口使用，
// 取代那里只适用于 A7xx 的 NativeAdrenoRing.cpp。每次提交前后的命令依据 Linux v6.6 a6xx_gpu.c 的 a6xx_submit 和
// a6xx_set_pagetable。与 A7xx 相比：只有一个命令线程（没有 BR/BV 之分），完成标志用 CACHE_FLUSH_TS 事件。
// 目前只用一个环，不做抢占。
#include "NativeAdrenoRing.h"
#include "AdrenoPM4.h"
#include "GpuCore.h"
#include <IOKit/IOLib.h>

// 上游的诊断代码会读这几个记录
extern "C" {
volatile uint32_t native_adreno_ring_log[4][4 + 112], native_adreno_ring_log_count;  // 最近四次提交：编号、起点、终点、长度、内容
volatile uint32_t native_adreno_table_switches[8];                                   // [0] 由 CP 切换页表的次数，其余由上游填写
volatile uint32_t native_adreno_wptr_fence[4];                                       // 写指针：次数、被丢弃过的、重写的、始终失败的
}

namespace {
// 事件（adreno_pm4.xml 的 vgt_event_type）
enum : uint32_t { EventInvalidateDepth = 0x18, EventInvalidateColor = 0x19, EventCacheInvalidate = 0x31, EventInterrupt = 1u << 31 };
enum : uint32_t { OpRegToMem = 0x3e, OpSmmuTableUpdate = 0x53, OpIndirectBuffer = 0x3f };
// 共享页的布局与上游一致：+4 是完成编号，+512 起是 64 组开始和结束时间
enum : uint32_t { FenceWord = 1, StampOffset = 512, StampSlots = 64, Margin = 8 };
constexpr uint32_t scratchFence = 0x0885;  // CP_SCRATCH(2)

// 拼一小段命令。放不下或参数不对时 ok 变为 false
struct Commands {
  uint32_t words[32], count = 0;
  bool ok = true;
  void packet(uint32_t opcode, const uint32_t *payload, uint32_t n) {
    if (!ok || count + 1 + n > 32 || AdrenoPM4Type7(opcode, n, &words[count]) != AdrenoPM4Success) { ok = false; return; }
    for (uint32_t i = 0; i < n; i++) words[count + 1 + i] = payload[i];
    count += 1 + n;
  }
  void event(uint32_t value) { packet(GPU_OP_EVENT_WRITE, &value, 1); }
  void write(uint32_t reg, uint32_t value) {
    if (!ok || count + 2 > 32 || AdrenoPM4Type4(reg, 1, &words[count]) != AdrenoPM4Success) { ok = false; return; }
    words[count + 1] = value;
    count += 2;
  }
  // 把 GPU 的常开计数器（64 位，19.2 MHz）存到 address
  void stamp(uint64_t address) {
    const uint32_t payload[3] = {GPU_CP_ALWAYS_ON_COUNTER | 2u << 18 | 1u << 30, static_cast<uint32_t>(address), static_cast<uint32_t>(address >> 32)};
    packet(OpRegToMem, payload, 3);
  }
};

uint32_t log2Of(size_t value) { uint32_t r = 0; while (value >>= 1) r++; return r; }
// 从 first 起的 count 个字写回内存，可能绕过环的末尾
int publishWords(const NativeAdrenoRingCache &cache, const volatile uint32_t *ring, uint32_t first, uint32_t count, uint32_t total) {
  uint32_t head = count < total - first ? count : total - first;
  return cache.publish(cache.cookie, ring + first, 4 * static_cast<size_t>(head)) ||
         (count > head && cache.publish(cache.cookie, ring, 4 * static_cast<size_t>(count - head)));
}
uint64_t stampAddress(uint64_t page, uint32_t fence, bool end) { return page + StampOffset + (fence % StampSlots) * 16 + (end ? 8 : 0); }
}  // namespace

IOReturn NativeAdrenoRing::poison() { poisoned_ = true; return kIOReturnIOError; }

// 图形核心没有准备好时，GMU 会丢掉写指针的写入并留下标记；清掉标记再写，最多 200 次
IOReturn NativeAdrenoRing::writeWptr(uint32_t value) {
  native_adreno_wptr_fence[0] = native_adreno_wptr_fence[0] + 1;
  for (unsigned tries = 0;; tries++) {
    if (io_.write32(io_.cookie, GPU_CP_RB_WPTR, value)) return poison();
    if (!io_.fence_status) return kIOReturnSuccess;
    uint32_t status = 0;
    if (io_.barrier(io_.cookie) || io_.fence_status(io_.fence_cookie, 0, &status)) return poison();
    if (!(status & 1)) return kIOReturnSuccess;
    if (!tries) native_adreno_wptr_fence[1] = native_adreno_wptr_fence[1] + 1;
    (void)io_.fence_status(io_.fence_cookie, 1, &status);
    if (tries == 200) {
      native_adreno_wptr_fence[3] = native_adreno_wptr_fence[3] + 1;
      return kIOReturnSuccess;  // 提交层发现编号没有前进时会用 kick() 再写一次
    }
    native_adreno_wptr_fence[2] = native_adreno_wptr_fence[2] + 1;
  }
}

IOReturn NativeAdrenoRing::readRptr(uint32_t *value) {
  uint32_t at = 0;
  if (io_.read32(io_.cookie, GPU_CP_RB_RPTR, &at) || at >= ring_bytes_ / 4) return poison();
  *value = rptr_shadow_ = at;
  return kIOReturnSuccess;
}

IOReturn NativeAdrenoRing::program() {
  const uint32_t writes[][2] = {
    {GPU_CP_RB_BASE, static_cast<uint32_t>(ring_iova_)}, {GPU_CP_RB_BASE + 1, static_cast<uint32_t>(ring_iova_ >> 32)},
    {GPU_CP_RB_CNTL, control_}, {GPU_CP_RB_WPTR, 0}, {scratchFence, 0},
  };
  for (auto &w : writes) if (io_.write32(io_.cookie, w[0], w[1])) return poison();
  return readRptr(&next_);
}

IOReturn NativeAdrenoRing::attach(const NativeAdrenoRingIo *io, const NativeAdrenoRingCache *cache, void *ring, size_t ring_bytes, uint64_t ring_iova,
                                  void *fence, size_t fence_bytes, uint64_t fence_iova) {
  if (attached_ || poisoned_ || ring_ || fence_) return kIOReturnBusy;
  if (!io || !io->write32 || !io->read32 || !io->barrier || !cache || !cache->publish || !cache->acquire || !ring || !fence || ring_bytes < 8192 ||
      ring_bytes > (1u << 20) || (ring_bytes & (ring_bytes - 1)) || (ring_iova & (ring_bytes - 1)) || fence_bytes < 64 || (fence_iova & 7))
    return kIOReturnBadArgument;
  io_ = *io;
  cache_ = *cache;
  ring_ = static_cast<volatile uint32_t *>(ring);
  ring_bytes_ = ring_bytes;
  ring_iova_ = ring_iova;
  fence_ = static_cast<volatile uint32_t *>(fence);
  fence_bytes_ = fence_bytes;
  fence_iova_ = fence_iova;
  for (size_t i = 0; i < fence_bytes_ / 4; i++) fence_[i] = 0;
  if (cache_.publish(cache_.cookie, fence_, fence_bytes_)) return poison();
  // 每次读 32 字节；读到的位置从寄存器取，不写回内存
  control_ = log2Of(ring_bytes_ / 8) | 2u << 8 | 1u << 27;
  IOReturn status = program();
  if (status) return status;
  seqno_ = completed_ = submissions_ = 0;
  attached_ = true;
  return kIOReturnSuccess;
}

IOReturn NativeAdrenoRing::detach() {
  if (poisoned_) return kIOReturnBusy;
  if (!attached_) return kIOReturnNotReady;
  if (outstanding()) return kIOReturnBusy;
  attached_ = false;
  ring_ = fence_ = nullptr;
  ring_bytes_ = fence_bytes_ = 0;
  ring_iova_ = fence_iova_ = 0;
  next_ = rptr_shadow_ = seqno_ = completed_ = submissions_ = 0;
  return kIOReturnSuccess;
}

// 提交前：换了程序就切换页表并清空缓存，再让颜色和深度缓存失效
IOReturn NativeAdrenoRing::emitPrologue(uint32_t at, bool reset, bool table, uint32_t *end, uint32_t number) {
  const uint32_t mask = static_cast<uint32_t>(ring_bytes_ / 4 - 1);
  Commands c;
  if (table) {
    const uint32_t update[4] = {static_cast<uint32_t>(table_), static_cast<uint32_t>(table_ >> 32), 0, 0};
    c.packet(OpSmmuTableUpdate, update, 4);
  }
  if (reset) c.event(EventCacheInvalidate);
  if (stamps_) c.stamp(stampAddress(fence_iova_, number, false));
  c.event(EventInvalidateDepth);
  c.event(EventInvalidateColor);
  if (!c.ok) return poison();
  for (uint32_t i = 0; i < c.count; i++) ring_[(at + i) & mask] = c.words[i];
  *end = (at + c.count) & mask;
  return kIOReturnSuccess;
}

// 提交后：冲刷缓存，写完成编号并产生中断
IOReturn NativeAdrenoRing::emitFence(uint32_t at, uint32_t seqno, uint32_t *end) {
  const uint32_t mask = static_cast<uint32_t>(ring_bytes_ / 4 - 1);
  const uint64_t target = fence_iova_ + 4 * FenceWord;
  const uint32_t fence[4] = {GPU_EVENT_CACHE_FLUSH_TS | EventInterrupt, static_cast<uint32_t>(target), static_cast<uint32_t>(target >> 32), seqno};
  Commands c;
  c.write(scratchFence, seqno);
  c.packet(GPU_OP_EVENT_WRITE, fence, 4);
  if (!c.ok) return poison();
  for (uint32_t i = 0; i < c.count; i++) ring_[(at + i) & mask] = c.words[i];
  *end = (at + c.count) & mask;
  return kIOReturnSuccess;
}
IOReturn NativeAdrenoRing::emitFramedFence(uint32_t at, uint32_t seqno, uint32_t *end, bool) {
  if (stamps_) {
    const uint32_t mask = static_cast<uint32_t>(ring_bytes_ / 4 - 1);
    Commands c;
    c.stamp(stampAddress(fence_iova_, seqno, true));
    if (!c.ok) return poison();
    for (uint32_t i = 0; i < c.count; i++) ring_[(at + i) & mask] = c.words[i];
    at = (at + c.count) & mask;
  }
  return emitFence(at, seqno, end);
}
IOReturn NativeAdrenoRing::emitFramedFence(uint32_t at, uint32_t seqno, uint32_t *end) { return emitFramedFence(at, seqno, end, false); }

IOReturn NativeAdrenoRing::submitWords(const uint32_t *words, size_t word_count, uint32_t number, bool framed, bool, uint32_t *issued) {
  if (!issued) return kIOReturnBadArgument;
  *issued = 0;
  if (!attached_ || poisoned_) return kIOReturnNotReady;
  if (!words || !word_count) return kIOReturnBadArgument;
  const uint32_t total = static_cast<uint32_t>(ring_bytes_ / 4), mask = total - 1;
  const bool reset = framed && reset_pending_, table = reset && table_pending_;
  // 前后两段的长度：页表 5、失效 2 + 4、完成编号 7、两个时间各 4
  const uint32_t extra = 7 + (framed ? 4 + (reset ? 2 : 0) + (table ? 5 : 0) + (stamps_ ? 8 : 0) : 0);
  if (word_count > total - extra - Margin) return kIOReturnNoResources;
  uint32_t reader = 0;
  IOReturn status = readRptr(&reader);
  if (status) return status;
  if (word_count + extra + Margin > total - ((next_ - reader) & mask)) return kIOReturnNoResources;
  uint32_t at = next_, end = 0;
  if (framed && (status = emitPrologue(at, reset, table, &at, number))) return status;
  for (size_t i = 0; i < word_count; i++) ring_[(at + i) & mask] = words[i];
  at = (at + static_cast<uint32_t>(word_count)) & mask;
  if ((status = framed ? emitFramedFence(at, number, &end) : emitFence(at, number, &end))) return status;
  if (((end - next_) & mask) != word_count + extra) return poison();

  volatile uint32_t *record = native_adreno_ring_log[native_adreno_ring_log_count & 3];
  record[0] = number;
  record[1] = next_;
  record[2] = end;
  record[3] = (end - next_) & mask;
  for (uint32_t i = 0; i < 112; i++) record[4 + i] = i < record[3] ? ring_[(next_ + i) & mask] : 0;
  native_adreno_ring_log_count = native_adreno_ring_log_count + 1;

  if (publishWords(cache_, ring_, next_, (end - next_) & mask, total) || io_.barrier(io_.cookie)) return poison();
  if ((status = writeWptr(end))) return status;
  next_ = end;
  seqno_ = *issued = number;
  submissions_++;
  if (reset) reset_pending_ = false;
  if (table) {
    table_pending_ = false;
    native_adreno_table_switches[0] = native_adreno_table_switches[0] + 1;
  }
  return kIOReturnSuccess;
}
IOReturn NativeAdrenoRing::submit(const uint32_t *words, size_t count, uint32_t *fence) { return submitWords(words, count, seqno_ + 1, false, true, fence); }
IOReturn NativeAdrenoRing::submitFramed(const uint32_t *words, size_t count, uint32_t *fence) { return submitWords(words, count, seqno_ + 1, true, true, fence); }
IOReturn NativeAdrenoRing::submitFramed(const uint32_t *words, size_t count, uint32_t number, uint32_t *issued) {
  if (!issued) return kIOReturnBadArgument;
  *issued = 0;
  if (!number || static_cast<int32_t>(number - seqno_) <= 0) return kIOReturnBadArgument;
  return submitWords(words, count, number, true, true, issued);
}
IOReturn NativeAdrenoRing::submitUnfenced(const uint32_t *words, size_t count) {
  if (!attached_ || poisoned_) return kIOReturnNotReady;
  if (!words || !count) return kIOReturnBadArgument;
  const uint32_t total = static_cast<uint32_t>(ring_bytes_ / 4), mask = total - 1;
  uint32_t reader = 0;
  IOReturn status = readRptr(&reader);
  if (status) return status;
  if (count > total || count + Margin > total - ((next_ - reader) & mask)) return kIOReturnNoResources;
  for (size_t i = 0; i < count; i++) ring_[(next_ + i) & mask] = words[i];
  const uint32_t end = (next_ + static_cast<uint32_t>(count)) & mask;
  if (publishWords(cache_, ring_, next_, (end - next_) & mask, total) || io_.barrier(io_.cookie)) return poison();
  if ((status = writeWptr(end))) return status;
  next_ = end;
  return kIOReturnSuccess;
}

// 等 CP 读完所有命令，并且 GPU 除了 CPU 访问寄存器以外不再忙
IOReturn NativeAdrenoRing::idle(const NativeAdrenoRingClock *clock, uint32_t timeout_us) {
  if (!attached_ || poisoned_) return kIOReturnNotReady;
  if (!clock || !clock->now_us) return kIOReturnBadArgument;
  const uint64_t start = clock->now_us(clock->cookie);
  for (;;) {
    uint32_t reader = 0, status = 0;
    IOReturn result = readRptr(&reader);
    if (result) return result;
    if (reader == next_) {
      if (io_.read32(io_.cookie, GPU_RBBM_STATUS, &status)) return poison();
      if (!(status & ~1u)) return kIOReturnSuccess;
    }
    if (clock->now_us(clock->cookie) - start >= timeout_us) return kIOReturnTimeout;
    IODelay(10);
  }
}

NativeAdrenoRingFence NativeAdrenoRing::observeFence(uint32_t fence, const NativeAdrenoRingClock *clock, uint32_t timeout_us, uint32_t *observed) {
  if (observed) *observed = 0;
  if (!attached_ || poisoned_) return NativeAdrenoRingFencePoisoned;
  if (!fence || fence > seqno_) return NativeAdrenoRingFenceArgument;
  const bool timed = clock && clock->now_us;
  const uint64_t start = timed ? clock->now_us(clock->cookie) : 0;
  for (;;) {
    if (cache_.acquire(cache_.cookie, fence_, fence_bytes_)) { poison(); return NativeAdrenoRingFencePoisoned; }
    const uint32_t value = fence_[FenceWord];
    if (observed) *observed = value;
    if (value > seqno_) { poison(); return NativeAdrenoRingFencePoisoned; }
    if (value >= fence) return NativeAdrenoRingFenceComplete;
    if (!timed || clock->now_us(clock->cookie) - start >= timeout_us || (clock->idle && clock->idle(clock->cookie))) return NativeAdrenoRingFenceTimeout;
  }
}
NativeAdrenoRingFence NativeAdrenoRing::wait(uint32_t fence, const NativeAdrenoRingClock *clock, uint32_t timeout_us, uint32_t *observed) {
  uint32_t value = 0;
  NativeAdrenoRingFence result = observeFence(fence, clock, timeout_us, &value);
  if (observed) *observed = value;
  if (result == NativeAdrenoRingFenceComplete) completed_ = value;
  return result;
}
IOReturn NativeAdrenoRing::fenceValue(uint32_t *value) {
  if (!value) return kIOReturnBadArgument;
  *value = 0;
  if (!attached_) return kIOReturnNotReady;
  if (cache_.acquire(cache_.cookie, fence_, fence_bytes_)) return kIOReturnIOError;
  *value = fence_[FenceWord];
  return kIOReturnSuccess;
}
uint32_t NativeAdrenoRing::timeline(uint32_t fence, uint64_t *start, uint64_t *end) {
  if (!start || !end) return 0;
  *start = *end = 0;
  uint32_t status = (attached_ ? 1 : 0) | (stamps_ ? 2 : 0) | (fence_bytes_ >= StampOffset + StampSlots * 16 ? 4 : 0);
  if (status != 7 || cache_.acquire(cache_.cookie, fence_, fence_bytes_)) return status;
  const volatile uint32_t *slot = fence_ + (StampOffset + fence % StampSlots * 16) / 4;
  *start = static_cast<uint64_t>(slot[1]) << 32 | slot[0];
  *end = static_cast<uint64_t>(slot[3]) << 32 | slot[2];
  return status | 24;
}

// GPU 复位以后重新开始，编号从 completed 继续
IOReturn NativeAdrenoRing::restart(uint32_t completed) {
  if (!attached_) return kIOReturnNotReady;
  poisoned_ = false;
  for (size_t i = 0; i < fence_bytes_ / 4; i++) fence_[i] = 0;
  fence_[FenceWord] = completed;
  for (size_t i = 0; i < ring_bytes_ / 4; i++) ring_[i] = 0;
  if (cache_.publish(cache_.cookie, fence_, fence_bytes_) || cache_.publish(cache_.cookie, ring_, ring_bytes_)) return poison();
  IOReturn status = program();
  if (status) return status;
  seqno_ = completed_ = completed;
  context_ = 0;
  reset_pending_ = true;
  table_ = 0;
  table_pending_ = false;
  return kIOReturnSuccess;
}
IOReturn NativeAdrenoRing::kick() {
  if (!attached_ || poisoned_) return kIOReturnNotReady;
  return io_.barrier(io_.cookie) ? poison() : writeWptr(next_);
}

// ---- 供上游的挂起检查和诊断使用 ----

IOReturn NativeAdrenoRing::stallState(uint32_t *out) {
  // 后四项属于 A7xx 的第二个命令线程，这里总是 0
  static const uint16_t regs[NativeAdrenoRingStallWords] = {
    GPU_RBBM_STATUS, GPU_RBBM_STATUS + 1, GPU_RBBM_STATUS + 2, GPU_RBBM_STATUS3, GPU_RBBM_INT_0_STATUS, GPU_CP_HW_FAULT, GPU_CP_STATUS_1,
    GPU_CP_PROTECT_STATUS, GPU_CP_RB_RPTR, GPU_CP_RB_WPTR, GPU_CP_IB1_BASE, GPU_CP_IB1_BASE + 1, GPU_CP_IB1_REM_SIZE, GPU_CP_IB1_BASE + 3,
    GPU_CP_IB1_BASE + 4, GPU_CP_IB1_BASE + 5};
  if (!out) return kIOReturnBadArgument;
  for (unsigned i = 0; i < NativeAdrenoRingStallWords; i++) {
    out[i] = 0;
    if (regs[i] && io_.read32(io_.cookie, regs[i], &out[i])) return poison();
  }
  return kIOReturnSuccess;
}
IOReturn NativeAdrenoRing::progressState(uint32_t out[6]) {
  // 两级间接缓冲区的地址和剩余长度；剩余长度要加上已取出还没有执行的部分（CP_ROQ_AVAIL_IB1/IB2 的高 16 位）
  static const uint16_t regs[8] = {GPU_CP_IB1_BASE, GPU_CP_IB1_BASE + 1, GPU_CP_IB1_BASE + 3, GPU_CP_IB1_BASE + 4, GPU_CP_IB1_REM_SIZE, GPU_CP_IB1_BASE + 5, 0x949, 0x94a};
  if (!out) return kIOReturnBadArgument;
  if (!attached_) return kIOReturnNotReady;
  uint32_t v[8];
  for (unsigned i = 0; i < 8; i++) if (io_.read32(io_.cookie, regs[i], &v[i])) return kIOReturnIOError;
  for (unsigned i = 0; i < 6; i++) out[i] = v[i];
  out[4] += v[6] >> 16;
  out[5] += v[7] >> 16;
  return kIOReturnSuccess;
}
IOReturn NativeAdrenoRing::bvProgressState(uint32_t out[5]) {
  if (!out) return kIOReturnBadArgument;
  for (unsigned i = 0; i < 5; i++) out[i] = 0;
  return kIOReturnSuccess;
}
IOReturn NativeAdrenoRing::ibBefore(uint32_t rptr, uint64_t *iova, uint32_t *dwords) const {
  if (!ring_ || !iova || !dwords) return kIOReturnBadArgument;
  const uint32_t mask = static_cast<uint32_t>(ring_bytes_ / 4 - 1), header = ring_[(rptr - 4) & mask];
  if (header >> 28 != 7 || (header >> 16 & 0x7f) != OpIndirectBuffer || (header & 0x3fff) != 3) return kIOReturnUnsupported;
  *iova = static_cast<uint64_t>(ring_[(rptr - 2) & mask]) << 32 | ring_[(rptr - 3) & mask];
  *dwords = ring_[(rptr - 1) & mask] & 0xfffff;
  return kIOReturnSuccess;
}

// 停下总线：先停图形核心一侧，再停新的请求，最后停所有访问，每一步都等确认（a6xx_bus_clear_pending_transactions）
IOReturn NativeAdrenoRing::busHalt(bool gx_off, unsigned spins) {
  const struct { uint32_t reg, value; } steps[3] = {{GPU_RBBM_GBIF_HALT, 1}, {GPU_GBIF_HALT, 1}, {GPU_GBIF_HALT, 2}};
  if (!attached_) return kIOReturnNotReady;
  for (unsigned s = gx_off ? 0 : 1; s < 3; s++) {
    uint32_t ack = 0;
    unsigned i = 0;
    if (io_.write32(io_.cookie, steps[s].reg, steps[s].value)) return kIOReturnIOError;
    for (; i < spins; i++) {
      if (io_.read32(io_.cookie, steps[s].reg + 1, &ack)) return kIOReturnIOError;
      if (ack & steps[s].value) break;
    }
    if (i == spins) return kIOReturnTimeout;
  }
  return io_.write32(io_.cookie, GPU_GBIF_HALT, 0) ? kIOReturnIOError : kIOReturnSuccess;
}
IOReturn NativeAdrenoRing::drainBus(uint32_t *ack) {
  if (!attached_ || poisoned_ || !ack) return kIOReturnNotReady;
  ack[0] = ack[1] = 0;
  bool drained = true;
  for (unsigned s = 0; s < 2; s++) {
    if (io_.write32(io_.cookie, GPU_GBIF_HALT, s ? 3 : 1)) return poison();
    for (unsigned i = 0; i < 20000 && !(ack[s] & (1u << s)); i++) if (io_.read32(io_.cookie, GPU_GBIF_HALT + 1, &ack[s])) return poison();
    drained = drained && (ack[s] & (1u << s));
  }
  // 没有回应就不能说已经停下。总线仍要放开：上游只在记录现场时用它，之后 GPU 可能还要继续
  if (io_.write32(io_.cookie, GPU_GBIF_HALT, 0)) return poison();
  return drained ? kIOReturnSuccess : kIOReturnTimeout;
}

// ---- 抢占和第二个环：没有实现，上游不启用抢占时不会用到 ----

IOReturn NativeAdrenoRing::attachSecondary(const NativeAdrenoRingIo *, const NativeAdrenoRingCache *, void *, size_t, uint64_t, void *, size_t, uint64_t) { return kIOReturnUnsupported; }
IOReturn NativeAdrenoRing::setPreempt(uint64_t, uint64_t, uint64_t) { return kIOReturnUnsupported; }
IOReturn NativeAdrenoRing::resetExecutedTable(uint64_t) { return kIOReturnUnsupported; }
IOReturn NativeAdrenoRing::executedTable(uint64_t *) { return kIOReturnUnsupported; }
IOReturn NativeAdrenoRing::restoreWptr() { return kIOReturnSuccess; }
IOReturn NativeAdrenoRing::nudgePreemptYield(uint32_t) { return kIOReturnUnsupported; }
IOReturn NativeAdrenoRing::restorePreemptState(uint64_t (*)(void *), void *, uint32_t) { return kIOReturnUnsupported; }
IOReturn NativeAdrenoRing::writePreemptRecord(uint8_t *) const { return kIOReturnUnsupported; }
IOReturn NativeAdrenoRing::writePreemptWptr(uint8_t *) const { return kIOReturnUnsupported; }
IOReturn NativeAdrenoRing::restartSecondary(uint32_t) { return kIOReturnUnsupported; }
