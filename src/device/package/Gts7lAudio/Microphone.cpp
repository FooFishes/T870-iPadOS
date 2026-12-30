// 平板内置麦克风的硬件部分。接线见 TxMacro.h，与 ADSP 的对话见 MicLink.h。
//
// 声音的路径：麦克风 -> 解调器（TX macro）-> ADSP 的端口 -> ADSP 的会话 -> 内存里的 8 段缓冲区，每段 10 毫秒。
// ADSP 通过系统的 SMMU 访问内存，编号 0x1801（设备树 qcom,msm-audio-ion）。这里给它一张只含这块缓冲区的映射表
#include "Microphone.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "../Common/SmmuBank.h"
#include "../Gts7lDsp/DspLink.h"
#include "../Gts7lPcie/Rpmh.h"
#include "AudioRing.h"
#include "MicLink.h"
#include "TxMacro.h"

#define LOG(format, ...) IOLog("Gts7lMic: " format "\n", ##__VA_ARGS__)

namespace {
constexpr uint32_t periodFrames = 480, periodBytes = periodFrames * AUDIO_CHANNELS * sizeof(int16_t), periods = 8;
constexpr uint32_t windowBytes = PAGE_SIZE, tableBytes = 0x8000;
static_assert(periodBytes * periods <= windowBytes && periods <= MIC_MAX_PERIODS, "一页要放得下全部缓冲区");
constexpr uint64_t windowBus = 0x10000000;       // 设备树 qcom,iommu-dma-addr-pool
constexpr uint16_t stream = 0x1801;
constexpr uint64_t streamTag = static_cast<uint64_t>(stream & 0xf) << 32;   // ADSP 靠地址的高位知道用哪个编号
constexpr unsigned firstBank = 8, addressSpaceId = 0x18;

struct mic_link session;
IOLock *lock;                                    // 保护 session 和下面几个变量
DspChannel *channel;
MicSink sink;
void *sinkContext;
bool streaming, wanted;                          // wanted：系统要录音；streaming：这一次录音的声音可以交出去，系统一停止就不再是
uint32_t filled, delivered;                      // 这一次录音交出去了多少段、多少帧声音。全是 0 的样本是真的安静，也算
uint32_t emptyPeriods, shortPeriods, unreturned;  // 连一帧都没有的、不满一段的、没能还给 ADSP 的
struct audio_level level;                         // 从上一次写进日志以来的音量
struct audio_pick pick;                          // 交给系统的是哪一路，下一次录音沿用
constexpr const char *names[AUDIO_CHANNELS] = {"main", "sub"};
uint32_t sent, received;                         // 消息数，开头的一些写进日志
constexpr uint32_t logged = 48;

SmmuBank bank;
IOBufferMemoryDescriptor *window, *tables;

// ---- 与 ADSP 的对话 ----

// 写出一条消息的开头：头部是前五个字（类型和总长、发送方、接收方、标记、命令编号），后面是内容
void logMessage(const char *what, const void *data, size_t size) {
  uint32_t words[9] = {};
  memcpy(words, data, min(size, sizeof(words)));
  LOG("%s %zu bytes: %08x %08x %08x %08x %08x | %08x %08x %08x %08x", what, size, words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7], words[8]);
}

bool send(const void *data, uint32_t size) {
  if (sent++ < logged) logMessage("sent", data, size);
  return dsp_send(channel, data, size);
}

// 链路层自己的计数。对方每处理完一条就还回一个接收缓冲区，所以发送之后“their buffers”不减少说明它收下了
void logChannel(const char *when) {
  dsp::Link *link = channel->link;
  IOLockLock(link->lock);
  const struct glink_channel &c = link->glink->channels[channel->number];
  const uint32_t out = c.sent, in = c.received, theirs = c.theirsCount, ours = c.oursCount, broken = link->glink->broken;
  IOLockUnlock(link->lock);
  LOG("%s: channel sent %u received %u, their buffers %u, ours %u, link error %u; messages sent %u received %u strange %u", when, out, in, theirs, ours, broken, sent, received, session.strange);
}

void receive(void *, const void *data, size_t size) {
  uint32_t index = 0, bytes = 0, length = 0, generation = 0;
  uint8_t next[APR_MAX_MESSAGE];
  IOLockLock(lock);
  const uint32_t strange = session.strange;
  const enum mic_event event = mic_receive(&session, data, static_cast<uint32_t>(size), &index, &bytes);
  const bool odd = session.strange != strange;
  if (event == MIC_ANSWER) IOLockWakeup(lock, &session, false);
  const bool use = event == MIC_FILLED && streaming;
  if (use) {
    generation = session.generation;
    length = mic_read(&session, index, next, sizeof(next));
  }
  const uint32_t number = received++;
  IOLockUnlock(lock);
  if (number < logged || (odd && session.strange < logged)) logMessage(odd ? "received STRANGE" : "received", data, size);
  if (!use) return;

  int16_t samples[periodFrames * AUDIO_CHANNELS];
  barrier();
  memcpy(samples, static_cast<const uint8_t *>(window->getBytesNoCopy()) + index * periodBytes, sizeof(samples));
  // 取走以后马上把这一段还给 ADSP。还不回去就少一段，少得太多时由 watch() 重新开始
  const bool returned = send(next, length);
  const uint32_t frames = bytes / (AUDIO_CHANNELS * sizeof(int16_t));      // 不完整的一帧不要
  bool changed = false;
  uint32_t channel = 0;
  IOLockLock(lock);
  if (!returned) mic_read_failed(&session, generation, index);
  // 上面发送时可能等过，其间系统可能已经停止录音，甚至又开始了一次。交出去时仍持有锁，停止以后就不会再有旧的声音
  if (streaming && generation == session.generation) {
    if (!returned) unreturned++;
    if (!frames) emptyPeriods++;
    else {
      filled++;
      delivered += frames;
      if (bytes != periodBytes) shortPeriods++;
      audio_level_add(&level, samples, frames);
      changed = audio_pick_update(&pick, samples, frames);
      channel = pick.channel;
      if (sink) sink(sinkContext, samples + channel, frames);
    }
  }
  IOLockUnlock(lock);
  if (changed) LOG("the other microphone is silent, iPadOS now gets the %s microphone", names[channel]);
}

// 发出已经写好的命令并等待回答，最多 1 秒。结果在 session 里
enum class Reply { notSent, none, refused, given };
Reply exchange(const uint8_t *request, uint32_t size) {
  const bool gone = !send(request, size);
  uint64_t deadline;
  clock_interval_to_deadline(1, kSecondScale, &deadline);
  IOLockLock(lock);
  while (!gone && session.waiting && IOLockSleepDeadline(lock, &session, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {}
  const bool answered = !session.waiting;
  session.waiting = false;
  IOLockUnlock(lock);
  return gone ? Reply::notSent : answered ? Reply::given : Reply::none;
}

Reply command(enum mic_step step, bool undo = false) {
  uint8_t request[APR_MAX_MESSAGE];
  IOLockLock(lock);
  const uint32_t size = mic_request(&session, step, undo, request, sizeof(request));
  IOLockUnlock(lock);
  if (!size) return undo ? Reply::given : Reply::notSent;      // 这一步不需要撤销
  const Reply reply = exchange(request, size);
  const bool done = reply == Reply::given && !session.status;
  if (!done) {
    LOG("%s%s: %s, status %x", undo ? "undo " : "", mic_step_name(step), reply == Reply::notSent ? "NOT sent" : reply == Reply::given ? "REFUSED" : "NO answer", session.status);
    if (sent > logged) logMessage("the request was", request, size);
  }
  return done ? Reply::given : reply == Reply::given ? Reply::refused : reply;
}

// ---- 哪些服务在运行 ----

unsigned aliveProbe = MIC_PROBES;                // 用来确认 ADSP 还在的那一条，MIC_PROBES 表示没有

bool probe(unsigned index) {
  uint8_t request[APR_MAX_MESSAGE];
  IOLockLock(lock);
  const uint32_t size = mic_ask(&session, index, request, sizeof(request));
  IOLockUnlock(lock);
  const Reply reply = exchange(request, size);
  const struct mic_probe &p = mic_probes[index];
  if (reply == Reply::given) LOG("service %u %s: answers %x, status %x, first word %x", p.service, p.name, session.answer, session.status, session.word);
  else LOG("service %u %s: %s", p.service, p.name, reply == Reply::none ? "NO answer" : "NOT sent");
  return reply == Reply::given;
}
bool alive() { return aliveProbe < MIC_PROBES && probe(aliveProbe); }

// 逐个询问。录音只需要 AFE、ASM 和 ADM；核心服务没有回答时也可以继续，但要写明
bool survey() {
  bool answers[MIC_PROBES];
  for (unsigned i = 0; i < MIC_PROBES; i++) {
    answers[i] = probe(i);
    if (answers[i] && aliveProbe == MIC_PROBES && i != MIC_PROBE_AFE_STOP) aliveProbe = i;
    if (answers[i] && i == MIC_PROBE_STATE) session.adsp_state = session.word;
  }
  logChannel("after asking");
  const bool afe = answers[MIC_PROBE_AFE] || answers[MIC_PROBE_AFE_STOP];
  LOG("audio services: core %s, start-up %s, state %x, AFE %s, ASM %s, ADM %s", answers[MIC_PROBE_VERSIONS] ? "yes" : "NO", answers[MIC_PROBE_STATE] ? "finished" : "NOT finished",
      session.adsp_state, afe ? "yes" : "NO", answers[MIC_PROBE_ASM] ? "yes" : "NO", answers[MIC_PROBE_ADM] ? "yes" : "NO");
  return afe && aliveProbe < MIC_PROBES;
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

// 时钟和数据引脚各看 200 次，数有多少次是高电平。数据约一半是高电平说明麦克风在工作，一直不变说明没有回应。
// 时钟是输出引脚，这里总是读到 0，正常工作时也一样（v137）
void logPins(const char *when) {
  unsigned highs[AUDIO_PINS] = {};
  for (unsigned i = 0; i < 200; i++) {
    for (unsigned k = 0; k < AUDIO_PINS; k++) highs[k] += codec.pins.read(Codec::offset(AUDIO_PIN_LEVEL(6 + k))) & 1;
    IODelay(1 + i % 7);                          // 间隔不固定，免得总是落在时钟的同一处
  }
  LOG("%s: high out of 200: main clock %u data %u, sub clock %u data %u", when, highs[0], highs[1], highs[2], highs[3]);
}

// ---- 主麦克风的供电 ----

// 只在它没有打开时才打开，电压固定 1.8 V，之后一直开着，与安卓相同。gts7l-mic-supply=0 时只读
void supplyMain() {
  static Rpmh rpmh;
  static bool ready;
  struct command_entry entry;
  uint32_t wanted = 1;
  PE_parse_boot_argn("gts7l-mic-supply", &wanted, sizeof(wanted));
  if (!ready && !(ready = rpmh.start())) { LOG("cannot reach the supply hardware"); return; }
  if (!rpmh.find("ldoc4", &entry)) { LOG("ldoc4 is not in the command database"); return; }
  uint32_t on = 0;
  auto look = [&](const char *when) {
    uint32_t volts = 0, mode = 0;
    const bool ok = rpmh.read(entry.address, &volts) && rpmh.read(entry.address + 4, &on) && rpmh.read(entry.address + 8, &mode);
    LOG("supply ldoc4 at %05x %s: %s, %u mV, %s, mode %u, raw %08x %08x", entry.address, when, ok ? "read" : "NO ANSWER", volts & 0xffff, on & 1 ? "on" : "off", mode & 0xff, volts, on);
    return ok;
  };
  if (!look("before") || (on & 1) || !wanted) return;
  const RpmhCommand commands[] = {{entry.address, 1800}, {entry.address + 4, 1}};
  LOG("supply ldoc4 1800 mV %s", rpmh.write(commands, 2) ? "accepted" : "NOT confirmed");
  look("after");
}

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
  // 状态寄存器的第 9、10 位是页表的格式，64 位格式时一直是 400，不是出错
  LOG("SMMU bank %u: status %d phase %u, sctlr %08x fault bits %x", bank.number, bank.status, bank.result.phase, bank.result.readback.sctlr, bank.result.fault_status & SmmuBank::faultBits);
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
      if (alive()) codec.stop();
      else LOG("the audio processor is gone, leaving the registers alone");
      codec.on = false;
    }
    command(static_cast<enum mic_step>(step), true);
  }
}

// 把全部缓冲区交给 ADSP，之后才能开始。有一段发不出去就不算成功：链路断了，录不到声音。
// 系统已经停止录音时不再交，也不算失败，由 watch() 发现以后撤销
bool lend() {
  IOLockLock(lock);
  filled = delivered = emptyPeriods = shortPeriods = unreturned = 0;
  pick.level = {};
  streaming = wanted;
  IOLockUnlock(lock);
  for (uint32_t i = 0; i < periods; i++) {
    uint8_t request[APR_MAX_MESSAGE];
    IOLockLock(lock);
    const bool asked = streaming;
    const uint32_t size = asked ? mic_read(&session, i, request, sizeof(request)) : 0;
    IOLockUnlock(lock);
    if (!asked) return true;
    if (!send(request, size)) { LOG("period %u NOT sent", i); return false; }
  }
  return true;
}

// ADSP 说开始了不等于有声音。第一段正常在 10 毫秒后写满，等 1 秒还没有就是没有
bool hear() {
  for (unsigned waited = 0; waited < 1000; waited += 10) {
    IOLockLock(lock);
    const bool some = filled != 0 || !streaming;     // 系统已经停止录音时不用再等
    IOLockUnlock(lock);
    if (some) return true;
    IOSleep(10);
  }
  LOG("NO sound within a second after the start, %u empty %u strange %u stale", emptyPeriods, session.strange, session.stale);
  return false;
}

// 走到 last 为止。失败时撤销已经完成的步骤
bool advance(int last) {
  for (int step = MIC_VOTE_MACRO; step <= last; step++) {
    if (step == MIC_CODEC_READY) codec.start();
    if (step == MIC_RUN && !lend()) { undo(step - 1); return false; }
    const Reply reply = command(static_cast<enum mic_step>(step));
    // 没有回答的那一步可能其实做成了，不撤销它，下一次就会因为“已经打开”而失败
    if (reply != Reply::given) { undo(reply == Reply::none && mic_undo_blind(static_cast<enum mic_step>(step)) ? step : step - 1); return false; }
  }
  if (last == MIC_RUN && !hear()) { undo(last); return false; }
  return true;
}

void clearLevel() { IOLockLock(lock); level = {}; IOLockUnlock(lock); }

// 左边是主麦克风 DMIC1，右边是副麦克风 DMIC3。返回主麦克风有没有声音
bool logStream(const char *when) {
  IOLockLock(lock);
  const struct audio_level l = level;
  const uint32_t channel = pick.channel;
  level = {};
  IOLockUnlock(lock);
  const uint32_t left = audio_level_rms10(&l, 0), right = audio_level_rms10(&l, 1);
  LOG("%s: %u frames; main peak %u rms %u.%u mean %d; sub peak %u rms %u.%u mean %d; %u periods, %u short, %u empty, %u not returned, %u stale, %u strange, using %s", when, l.frames, l.peak[0], left / 10, left % 10, audio_level_mean(&l, 0),
      l.peak[1], right / 10, right % 10, audio_level_mean(&l, 1), filled, shortPeriods, emptyPeriods, unreturned, session.stale, session.strange, names[channel]);
  const uint32_t fault = bank.fault() & SmmuBank::faultBits;
  if (fault) LOG("SMMU FAULT %08x at %llx, reason %08x", fault, bank.faultAddress(), bank.faultReason());
  return left >= AUDIO_SILENT_RMS10;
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

// 改动以后等一下再量，免得把切换时的响声算进去
void measure(const char *what, const struct codec_write *change, uint32_t count) {
  codec.apply(change, count);
  IOSleep(200);
  clearLevel();
  IOSleep(1000);
  logStream(what);
}

// 录 10 秒，前 2 秒主麦克风的供电保持原样，然后打开：主麦克风应当从没有声音变成有声音。
// 接着做几项不需要有人出声的检查：
//   主麦克风仍然没有声音时，改听时钟的另一个边沿，排除左右接反；
//   增益从平时的 1 dB 升到 18 dB，底噪应当大到 7 倍左右，再改回来，说明数据确实来自解调器；
//   依次停掉两只麦克风的时钟，停掉的那一路应当几乎没有声音，另一路不变，说明声音确实来自那只麦克风
void rehearse() {
  IOLockLock(lock);
  wanted = true;                                 // 这里没有系统来要求录音
  IOLockUnlock(lock);
  if (!advance(MIC_RUN)) return;
  clearLevel();
  bool heard = false;
  for (int second = 1; second <= 10; second++) {
    IOSleep(1000);
    heard = logStream(second <= 2 ? "recording, supply as found" : "recording");
    if (second != 2) continue;
    if (alive()) logPins("supply as found");
    supplyMain();
    IOSleep(200);                                // 麦克风上电以后的响声不算
    clearLevel();
  }
  logChannel("recording");
  if (alive()) {
    codec.report("while recording");
    logPins("while recording");
    if (!heard) {
      measure("main microphone silent, other clock edge", &mic_codec_other_edge, 1);
      measure("main clock edge again", &mic_codec_main_edge, 1);
    }
    measure("gain 18 dB", mic_codec_test_gain, 2);
    measure("gain 1 dB again", mic_codec_gain, 2);
    measure("sub microphone stopped", &mic_codec_silence[1], 1);
    measure("both microphones stopped", &mic_codec_silence[0], 1);
  }
  undo(MIC_RUN);

  // 系统会反复开始和停止，所以再来一次
  if (!advance(MIC_RUN)) return;
  clearLevel();
  IOSleep(1000);
  logStream("second recording");
  undo(MIC_RUN);
}

// condition 是 wanted 或者 streaming。它成立时等 milliseconds，返回它是否仍然成立
bool stay(uint32_t milliseconds, const bool &condition) {
  uint64_t deadline;
  clock_interval_to_deadline(milliseconds, kMillisecondScale, &deadline);
  IOLockLock(lock);
  while (condition && IOLockSleepDeadline(lock, &wanted, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {}
  const bool still = condition;
  IOLockUnlock(lock);
  return still;
}

// 等到系统不录了，返回 true。它停止以后马上又开始时也一样：这一次录音已经作废，要从头再来。每秒看一次声音来得够不够快（audio_flows），不够，或者大半缓冲区没能还给 ADSP，就返回 false。
// 前 30 秒每 5 秒记一次音量
bool watch(unsigned *lasted) {
  struct audio_flow flow = {};
  for (unsigned seconds = 0;; seconds++) {
    *lasted = seconds;
    if (seconds && seconds <= 30 && seconds % 5 == 0) logStream("recording");
    if (!stay(1000, streaming)) return true;
    IOLockLock(lock);
    const uint32_t frames = delivered - flow.before, lent = static_cast<uint32_t>(__builtin_popcount(session.lent));
    const bool flows = audio_flows(&flow, delivered);
    IOLockUnlock(lock);
    if (flows && lent >= periods / 2) continue;
    LOG("sound stopped arriving after %u periods, %u frames in the last second, %u of %u buffers at the audio processor, %u short, %u empty", filled, frames, lent, periods, shortPeriods,
        emptyPeriods);
    return false;
  }
}

[[noreturn]] void serve(void *, wait_result_t) {
  unsigned failures = 0;
  for (;;) {
    IOLockLock(lock);
    while (!wanted) { failures = 0; IOLockSleep(lock, &wanted, THREAD_UNINT); }
    IOLockUnlock(lock);
    clearLevel();
    const bool ok = advance(MIC_RUN);
    LOG("recording %s", ok ? "started" : "FAILED");
    if (ok) {
      unsigned lasted;
      const bool asked = watch(&lasted);
      if (asked || lasted >= 10) failures = 0;   // 录了一阵才断的，重新计数
      logStream("stopping");
      undo(MIC_RUN);
      if (asked) continue;
    }
    // 系统还在录，它自己不会再要求一次，所以由这里重试：先隔半秒，一次比一次久，最长 32 秒。
    // 其间系统录到的是静音（AudioRing.h）
    if (stay(500u << min(failures, 6u), wanted)) LOG("starting again, %u failures before", ++failures);
  }
}
}  // namespace

void mic_listen(bool on) {
  if (!lock) return;
  IOLockLock(lock);
  wanted = on;
  // 从现在起，还在路上的声音都不算数。等 serve() 醒来再作废就晚了：系统可能已经又开始了一次
  if (!on) { streaming = false; mic_abandon(&session); }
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
  // 服务可能比通道晚一点就绪
  IOSleep(200);
  logChannel("open");
  bool ready = survey();
  if (!ready) { IOSleep(5000); ready = survey(); }
  LOG("audio services %s", ready ? "ready" : "NOT ready");
  if (!ready || level < 3) return false;

  if (!codec.map()) { LOG("cannot map the registers"); return false; }
  if (level < 8 && !check(level)) return false;
  if (level < 7) return false;

  LOG("level 7: recording");
  if (!openWindow()) { LOG("no buffer for the audio processor"); return false; }
  if (level == 7) { rehearse(); return false; }
  supplyMain();

  thread_t thread;
  if (kernel_thread_start(serve, nullptr, &thread) != KERN_SUCCESS) return false;
  thread_deallocate(thread);
  LOG("ready for iPadOS");
  return true;
}
