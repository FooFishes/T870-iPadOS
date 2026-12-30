// 平板内置麦克风的硬件部分。接线见 TxMacro.h，与 ADSP 的对话见 MicLink.h。
//
// 声音的路径：麦克风 -> 解调器（TX macro）-> ADSP 的端口 -> ADSP 的会话 -> 内存里的 8 段缓冲区，每段 10 毫秒。
// ADSP 通过系统的 SMMU 访问内存，编号 0x1801（设备树 qcom,msm-audio-ion）。这里给它一张只含这块缓冲区的映射表
#include "Microphone.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include "../Common/SmmuBank.h"
#include "../Gts7lDsp/RemoteProcessor.h"
#include "AudioRing.h"
#include "MicLink.h"
#include "TxMacro.h"

#define LOG(format, ...) IOLog("Gts7lMic: " format "\n", ##__VA_ARGS__)

namespace {
constexpr uint32_t periodFrames = 480, periodBytes = periodFrames * AUDIO_CHANNELS * sizeof(int16_t), periods = 8;
constexpr uint32_t windowBytes = PAGE_SIZE, tableBytes = 0x8000;
static_assert(periodBytes * periods <= windowBytes, "一页要放得下全部缓冲区");
constexpr uint64_t windowBus = 0x10000000;       // 设备树 qcom,iommu-dma-addr-pool
constexpr uint16_t stream = 0x1801;
constexpr uint64_t streamTag = static_cast<uint64_t>(stream & 0xf) << 32;   // ADSP 靠地址的高位知道用哪个编号
constexpr unsigned firstBank = 8, addressSpaceId = 0x18;

struct mic_link session;
IOLock *lock;                                    // 保护 session 和下面几个变量
DspChannel *channel;
MicSink sink;
void *sinkContext;
bool streaming, wanted;
uint32_t filled, shortPeriods, peak;

SmmuBank bank;
IOBufferMemoryDescriptor *window, *tables;

// ---- 与 ADSP 的对话 ----

void receive(void *, const void *data, size_t size) {
  uint32_t index = 0, bytes = 0, length = 0;
  uint8_t next[APR_MAX_MESSAGE];
  IOLockLock(lock);
  const enum mic_event event = mic_receive(&session, data, static_cast<uint32_t>(size), &index, &bytes);
  if (event == MIC_ANSWER) IOLockWakeup(lock, &session, false);
  const bool use = event == MIC_FILLED && streaming;
  if (use) {
    filled++;
    if (bytes != periodBytes) shortPeriods++;
    length = mic_read(&session, index, next, sizeof(next));
  }
  IOLockUnlock(lock);
  if (!use) return;

  int16_t samples[periodFrames * AUDIO_CHANNELS];
  barrier();
  memcpy(samples, static_cast<const uint8_t *>(window->getBytesNoCopy()) + index * periodBytes, sizeof(samples));
  // 取走以后马上把这一段还给 ADSP
  dsp_send(channel, next, length);
  peak = max(peak, audio_peak(samples, bytes / sizeof(int16_t)));
  if (sink) sink(sinkContext, samples, bytes / (AUDIO_CHANNELS * sizeof(int16_t)));
}

// 执行一步并等待回答，最多 1 秒
bool command(enum mic_step step, bool undo = false) {
  uint8_t request[APR_MAX_MESSAGE];
  IOLockLock(lock);
  const uint32_t size = mic_request(&session, step, undo, request, sizeof(request));
  IOLockUnlock(lock);
  if (!size) return undo;                        // 这一步不需要撤销
  const bool sent = dsp_send(channel, request, size);
  uint64_t deadline;
  clock_interval_to_deadline(1, kSecondScale, &deadline);
  IOLockLock(lock);
  while (sent && session.waiting && IOLockSleepDeadline(lock, &session, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {}
  const bool answered = sent && !session.waiting;
  session.waiting = false;
  const uint32_t status = session.status;
  IOLockUnlock(lock);
  if (!answered || status) LOG("%s%s: %s, status %x", undo ? "undo " : "", mic_step_name(step), !sent ? "NOT sent" : answered ? "REFUSED" : "NO answer", status);
  return answered && !status;
}

// ---- 寄存器 ----

struct Codec {
  Registers pins, tx, va;
  bool on = false;
  bool map() {
    return pins.base || (pins.adopt(mapPhysical(AUDIO_PINS_BASE, 0x10000, 0)) && tx.adopt(mapPhysical(TX_MACRO_BASE, 0x1000, 0)) &&
                         va.adopt(mapPhysical(VA_MACRO_BASE, 0x1000, 0)));
  }
  const Registers &block(uint32_t address) const { return address >= AUDIO_PINS_BASE ? pins : address >= VA_MACRO_BASE ? va : tx; }
  static uint32_t offset(uint32_t address) { return address & (address >= AUDIO_PINS_BASE ? 0xffff : 0xfff); }

  void apply(const struct codec_write *list, uint32_t count) const {
    for (uint32_t i = 0; i < count; i++) {
      const struct codec_write &w = list[i];
      const Registers &registers = block(w.address);
      const uint32_t at = offset(w.address);
      if (w.mask) registers.write(at, (registers.read(at) & ~w.mask) | w.value);
      if (w.wait) IOSleep(w.wait);
    }
  }
  void start() { on = true; apply(mic_codec_start, mic_codec_start_count); }
  void stop() { apply(mic_codec_stop, mic_codec_stop_count); }
  // 每行四个。先写出名称再读，万一读的时候停住，日志能说明是哪一组
  void report(const char *when, uint32_t total = mic_codec_probe_count) const {
    for (uint32_t i = 0; i < total; i += 4) {
      const uint32_t count = min(4u, total - i);
      LOG("reading %s from %07x", when, mic_codec_probes[i].address);
      uint32_t v[4] = {};
      const char *n[4] = {"", "", "", ""};
      for (uint32_t k = 0; k < count; k++) {
        n[k] = mic_codec_probes[i + k].name;
        v[k] = block(mic_codec_probes[i + k].address).read(offset(mic_codec_probes[i + k].address));
      }
      LOG("%s: %s %x, %s %x, %s %x, %s %x", when, n[0], v[0], n[1], v[1], n[2], v[2], n[3], v[3]);
    }
  }
} codec;

// ---- 内存 ----

IOBufferMemoryDescriptor *contiguous(uint32_t bytes, uint64_t *physical) {
  auto *memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) |
    static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) | static_cast<IOOptionBits>(kIOMapWriteCombineCache), bytes, PAGE_SIZE);
  IOByteCount length = 0;
  *physical = memory ? memory->getPhysicalSegment(0, &length, kIOMemoryMapperNone) : 0;
  if (*physical && length >= bytes) return memory;
  OSSafeReleaseNULL(memory);
  return nullptr;
}

// 登记表里 ADSP 音频用的那一项：已有时用原来的，没有时找空项。同时返回会不会与别的项冲突
int findEntry(bool *taken) {
  *taken = false;
  for (unsigned i = 0; i < bank.entries; i++) {
    if (!gpu_smr_overlaps(bank.smr[i], stream, 0)) continue;
    LOG("SMMU entry %u already matches stream %x: %08x -> %08x", i, stream, bank.smr[i], bank.s2cr[i]);
    if (bank.smr[i] == gpu_smr(stream, 0)) return static_cast<int>(i);
    *taken = true;
  }
  return -1;
}

bool openStream(const ArmSmmu4KConfig *config, const ArmSmmu4KResult *result) {
  bool taken;
  if (!bank.readTable()) return false;
  const int own = findEntry(&taken);
  if (taken) { LOG("stream %x belongs to a wider entry", stream); return false; }
  const bool ready = bank.program(config, result, firstBank, addressSpaceId);
  LOG("SMMU bank %u: status %d phase %u, sctlr %08x fault %08x", bank.number, bank.status, bank.result.phase, bank.result.readback.sctlr, bank.result.fault_status);
  if (!ready) return false;
  int tried = 0;
  for (int entry = own >= 0 ? own : static_cast<int>(bank.entries) - 1; entry >= 0 && tried < 4; entry--) {
    if (entry != own && (bank.smr[entry] & (GPU_SMR_VALID | 0x7fff))) continue;
    tried++;
    const bool placed = bank.attach(static_cast<unsigned>(entry), gpu_smr(stream, 0));
    LOG("SMMU entry %d: stream %x -> bank %u %s", entry, stream, bank.number, placed ? "accepted" : "refused");
    if (placed) return true;
    if (own >= 0) break;
  }
  return false;
}

bool openWindow() {
  if (window) return bank.offset != 0;
  static ArmSmmu4KConfig config;
  static ArmSmmu4KResult result;
  uint64_t physical = 0, tablesAt = 0;
  window = contiguous(windowBytes, &physical);
  tables = contiguous(tableBytes, &tablesAt);
  if (!window || !tables) { LOG("no memory"); return false; }
  auto clear = [](IOBufferMemoryDescriptor *memory) {
    auto *words = static_cast<volatile uint64_t *>(memory->getBytesNoCopy());
    for (IOByteCount i = 0; i < memory->getLength() / 8; i++) words[i] = 0;
  };
  clear(window);
  clear(tables);
  // 音频处理器不与处理器缓存保持一致，两边都不经过缓存
  const ArmSmmu4KRange range = {windowBus, physical, windowBytes, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
  config = {32, 36, tablesAt, windowBytes / 4096};
  const ArmSmmu4KStatus status = ArmSmmu4KBuild(&config, &range, 1, static_cast<uint64_t *>(tables->getBytesNoCopy()), tableBytes / 4096, &result);
  barrier();
  if (status != ArmSmmu4KSuccess) { LOG("page tables: status %d", status); return false; }
  gts7l_smmu_lock();
  const bool ok = openStream(&config, &result);
  gts7l_smmu_unlock();
  return ok;
}

// ---- 开始和停止 ----

// 撤销 last 以及它之前的步骤。音频寄存器靠 ADSP 供电，它没有回答时不能再碰
void undo(int last) {
  IOLockLock(lock);
  streaming = false;
  IOLockUnlock(lock);
  for (int step = last; step >= 0; step--) {
    if (step == MIC_CODEC_READY - 1 && codec.on) {
      if (command(MIC_STATE)) codec.stop();
      else LOG("the audio processor is gone, leaving the registers alone");
      codec.on = false;
    }
    command(static_cast<enum mic_step>(step), true);
  }
}

// 走到 last 为止。失败时撤销已经完成的步骤
bool advance(int last) {
  for (int step = 0; step <= last; step++) {
    if (step == MIC_CODEC_READY) codec.start();
    if (step == MIC_RUN) {
      IOLockLock(lock);
      filled = shortPeriods = 0;
      streaming = true;
      IOLockUnlock(lock);
      for (uint32_t i = 0; i < periods; i++) {
        uint8_t request[APR_MAX_MESSAGE];
        dsp_send(channel, request, mic_read(&session, i, request, sizeof(request)));
      }
    }
    if (!command(static_cast<enum mic_step>(step))) { undo(step - 1); return false; }
  }
  return true;
}

void logStream(const char *when) {
  LOG("%s: %u periods, %u short, peak %u, %u strange messages, SMMU fault %08x at %llx", when, filled, shortPeriods, peak, session.strange, bank.fault(), bank.faultAddress());
  peak = 0;
}

// 3 到 6 级。每一级做完都撤销，为下一级重新开始
bool check(uint32_t level) {
  LOG("level 3: power and clocks");
  if (!advance(MIC_CODEC_READY - 1)) return false;
  LOG("votes %x %x, clocks on", session.vote[0], session.vote[1]);
  if (level >= 4) { LOG("level 4: registers"); codec.report("before", mic_codec_early_count); }
  if (level >= 5) {
    LOG("level 5: microphones and decimators");
    codec.start();
    codec.report("after");
  }
  undo(MIC_CODEC_READY - 1);
  LOG("power and clocks returned");
  if (level < 6) return false;

  LOG("level 6: audio port");
  if (!advance(MIC_AFE_START)) return false;
  LOG("port started");
  IOSleep(100);
  undo(MIC_AFE_START);
  LOG("port stopped");
  return true;
}

void rehearse() {
  if (!advance(MIC_RUN)) return;
  for (int second = 1; second <= 10; second++) { IOSleep(1000); logStream("recording"); }
  if (command(MIC_STATE)) codec.report("while recording");
  undo(MIC_RUN);
}

[[noreturn]] void serve(void *, wait_result_t) {
  bool on = false;
  for (;;) {
    IOLockLock(lock);
    while (wanted == on) IOLockSleep(lock, &wanted, THREAD_UNINT);
    const bool next = wanted;
    IOLockUnlock(lock);
    if (next) {
      const bool ok = advance(MIC_RUN);
      LOG("recording %s", ok ? "started" : "FAILED");
      on = true;
      if (!ok) {                                 // 等系统停止之后才再试
        IOLockLock(lock);
        while (wanted) IOLockSleep(lock, &wanted, THREAD_UNINT);
        IOLockUnlock(lock);
        on = false;
      }
    } else {
      logStream("stopping");
      undo(MIC_RUN);
      on = false;
    }
  }
}
}  // namespace

void mic_listen(bool on) {
  if (!lock) return;
  IOLockLock(lock);
  wanted = on;
  IOLockWakeup(lock, &wanted, false);
  IOLockUnlock(lock);
}

bool mic_prepare(uint32_t level, MicSink receiver, void *context) {
  if (!level) return false;
  if (!isThisChip()) { LOG("not an SM8250"); return false; }
  lock = IOLockAlloc();
  sink = receiver;
  sinkContext = context;

  LOG("level 1: state");
  bool taken;
  if (!lock || !bank.readTable()) { LOG("cannot read the state"); return false; }
  LOG("SMMU has %u entries, stream %x %s", bank.entries, stream, findEntry(&taken) >= 0 ? "has its own entry" : taken ? "is TAKEN" : "is free");
  if (level < 2) return false;

  LOG("level 2: audio processor");
  mic_link_init(&session, windowBus | streamTag, periodBytes, periods);
  if (!dsp_start(Processor::audio)) { LOG("the audio processor is not running"); return false; }
  channel = dsp_open(Processor::audio, "apr_audio_svc", receive, nullptr);
  if (!channel) { LOG("no audio channel"); return false; }
  // 服务比通道晚一点就绪
  bool ready = false;
  for (int i = 0; i < 30 && !(ready = command(MIC_STATE)); i++) IOSleep(200);
  LOG("audio services %s, state %x", ready ? "ready" : "NOT ready", session.adsp_state);
  if (!ready || level < 3) return false;

  if (!codec.map()) { LOG("cannot map the registers"); return false; }
  if (level < 8 && !check(level)) return false;
  if (level < 7) return false;

  LOG("level 7: recording");
  if (!openWindow()) { LOG("no buffer for the audio processor"); return false; }
  if (level == 7) { rehearse(); return false; }

  thread_t thread;
  if (kernel_thread_start(serve, nullptr, &thread) != KERN_SUCCESS) return false;
  thread_deallocate(thread);
  LOG("ready for iPadOS");
  return true;
}
