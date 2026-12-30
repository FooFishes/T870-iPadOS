// SM-T870 的声音设备：把内置麦克风作为一个 IOAudio2Device 交给 iPadOS。
//
// 系统自带的声音服务（CoreAudio HAL）在注册表里查找 IOAudio2Device，读它的属性，再映射两块共享内存：
//   - 引擎状态：走完一圈的帧数和时刻，每圈更新一次。系统据此推算现在录到了哪里
//   - 环形缓冲区：16 位 48 kHz，一圈 8192 帧，麦克风是单声道（原因见 AudioRing.h），扬声器是双声道
// 属性的名称取自 CoreAudio 里 HALS_IOA2UCDevice 用到的文字，以及上游 UniXNU 的 NativeIOA2Audio。
// 设备 UID 决定系统把它当成什么：VirtualAudio 认得 "Digital Mic"（内置麦克风）和 "Speaker"（内置扬声器）。
//
// 启动参数
//   gts7l-audio=1        发布麦克风，内容是 439 Hz 的测试音，不接触硬件（QEMU 测试用）
//   gts7l-audio-out=1    另外发布一个没有声音的扬声器。没有输出端时 iPadOS 不能正常录音，播放也没有时钟可以跟；
//                        麦克风起不来时仍然发布它
//   gts7l-mic=N          真正的麦克风，N 是走到第几步，见 Microphone.h；8 时发布给系统。1 到 7 是自检，用的也是真正的麦克风，
//                        与测试音无关，做完以后不发布麦克风
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSUnserialize.h>
#include <pexpert/pexpert.h>
#include "AudioRing.h"
#include "Microphone.h"
#include "OriginalAudioDevice.h"

#define LOG(format, ...) IOLog("Gts7lAudio: " format "\n", ##__VA_ARGS__)

namespace {
constexpr uint32_t fourcc(const char (&s)[5]) {
  return uint32_t(uint8_t(s[0])) << 24 | uint32_t(uint8_t(s[1])) << 16 | uint32_t(uint8_t(s[2])) << 8 | uint8_t(s[3]);
}
constexpr uint32_t STREAM = 1, SOURCE = 2;     // 音频流和“声音来源”选项的编号

struct Kind {
  const char *uid, *name, *direction;
  uint32_t terminal;          // USB 音频规范之外的四字符类型，系统用它区分麦克风和扬声器
  uint32_t channels;
  uint32_t latency, offset;   // 单位是帧
  uint32_t source;            // 声音来源；0 表示没有这个选项。录音之前 VirtualAudio 会选 imi1（第一个内置麦克风），选不上时在日志里报错
};
constexpr Kind microphone = {"Digital Mic", "Tab S7 Microphone", "input", fourcc("micr"), 1, 48, AUDIO_READ_BEHIND, fourcc("imi1")},
  speaker = {"Speaker", "Tab S7 Speaker", "output", fourcc("spkr"), 2, 48, 480, 0};
// 系统读到的位置比现在晚 offset 帧。一段 480 帧，又可能晚到 AUDIO_FEED_SLACK，要在被读到之前写好
static_assert(microphone.offset > 480 + AUDIO_FEED_SLACK, "读取的余量不够");
constexpr uint32_t fillMilliseconds = 10;      // 没有收到声音时，隔多久清一次前面的位置
static_assert(fillMilliseconds * AUDIO_RATE / 1000 * 2 < AUDIO_AHEAD, "清零的间隔太长");
}  // namespace

class Gts7lAudioDevice : public IOAudio2Device {
  OSDeclareDefaultStructors(Gts7lAudioDevice)
public:
  static Gts7lAudioDevice *publish(IOService *provider, const Kind &kind, bool live);
  void feed(const int16_t *source, uint32_t frames) {
    IOLockLock(lock);
    if (feeding) audio_feed_write(&position, samples(), audio_frames(&clock, mach_absolute_time()), client(), source, frames);
    IOLockUnlock(lock);
  }
  // 系统读到了哪一帧。它随时会改，只读一次
  uint64_t client() { return __atomic_load_n(&getIOEngineStatus()->clientInput, __ATOMIC_ACQUIRE); }
  int16_t *samples() const { return static_cast<int16_t *>(ring->getBytesNoCopy()); }

  void free() override {
    if (timer) { thread_call_cancel_wait(timer); thread_call_free(timer); }
    if (filler) { thread_call_cancel_wait(filler); thread_call_free(filler); }
    if (lock) IOLockFree(lock);
    OSSafeReleaseNULL(ring);
    IOAudio2Device::free();
  }
  IOReturn startIOEngine() override;
  IOReturn stopIOEngine() override;
  IOReturn getIOBufferForStream(uint32_t stream, IOOptionBits *options, IOMemoryDescriptor **memory) override {
    if (stream != STREAM || !memory) return kIOReturnBadArgument;
    ring->retain();
    *memory = ring;
    if (options) *options = 0;
    return kIOReturnSuccess;
  }
  IOReturn setStreamActive(uint32_t stream, uint32_t active) override {
    LOG("%s stream %u %s", kind->uid, stream, active ? "active" : "inactive");
    return kIOReturnSuccess;
  }
  // 来源只有一个：不管系统选哪个都算成功，并回答实际在用的是哪个
  IOReturn setControlValue(uint32_t control, uint32_t value, uint32_t *result) override {
    LOG("%s control %u set to %x, is %x", kind->uid, control, value, kind->source);
    if (control != SOURCE || !kind->source) return kIOReturnBadArgument;
    if (result) *result = kind->source;
    return kIOReturnSuccess;
  }

private:
  bool describe();
  void stamp();
  void arm();
  void fill();
  void logQuality(const char *what);
  static void tick(thread_call_param_t self, thread_call_param_t) { static_cast<Gts7lAudioDevice *>(self)->stamp(); }
  static void fillTick(thread_call_param_t self, thread_call_param_t) { static_cast<Gts7lAudioDevice *>(self)->fill(); }

  const Kind *kind;
  bool live;                  // 声音来自硬件，而不是测试音
  IOBufferMemoryDescriptor *ring;
  thread_call_t timer;
  struct audio_clock clock;
  uint64_t wrap;              // 已经报告的圈数
  // 以下只在声音来自硬件时使用。写声音、清零和启停在不同的线程里，由 lock 保护
  IOLock *lock;
  thread_call_t filler;
  bool feeding;
  struct audio_feed position; // 下一段声音写到哪里
  struct audio_quality quality;
};
OSDefineMetaClassAndStructors(Gts7lAudioDevice, IOAudio2Device)

// 属性必须在父类的 start 之前写好，它在最后登记服务，系统随即来读
bool Gts7lAudioDevice::describe() {
  constexpr unsigned long long rate = static_cast<unsigned long long>(AUDIO_RATE) << 32;   // 32.32 定点数
  const unsigned frame = kind->channels * sizeof(int16_t);
  char format[512];
  // format flags 0xc：有符号整数、紧密排列
  snprintf(format, sizeof(format),
    "<key>format ID</key><integer size=\"32\">%u</integer><key>format flags</key><integer size=\"32\">12</integer>"
    "<key>bytes per packet</key><integer size=\"32\">%u</integer><key>frames per packet</key><integer size=\"32\">1</integer>"
    "<key>bytes per frame</key><integer size=\"32\">%u</integer><key>channels per frame</key><integer size=\"32\">%u</integer>"
    "<key>bits per channel</key><integer size=\"32\">16</integer>", fourcc("lpcm"), frame, frame, kind->channels);

  char controls[640] = "";
  if (kind->source) snprintf(controls, sizeof(controls),
    "<key>controls</key><array><dict><key>control ID</key><integer size=\"32\">%u</integer>"
    "<key>base class</key><integer size=\"32\">%u</integer><key>class</key><integer size=\"32\">%u</integer>"
    "<key>scope</key><integer size=\"32\">%u</integer><key>element</key><integer size=\"32\">0</integer>"
    "<key>read only</key><false/><key>value</key><integer size=\"32\">%u</integer>"
    "<key>selectors</key><array><dict><key>value</key><integer size=\"32\">%u</integer><key>name</key><string>Bottom</string></dict></array>"
    "</dict></array>", SOURCE, fourcc("slct"), fourcc("dsrc"), fourcc("inpt"), kind->source, kind->source);

  constexpr size_t capacity = 4096;
  char *text = static_cast<char *>(IOMallocData(capacity));
  if (!text) return false;
  int length = snprintf(text, capacity,
    "<dict><key>device UID</key><string>%s</string><key>device name</key><string>%s</string>"
    "<key>device manufacturer</key><string>Samsung</string><key>model UID</key><string>%s</string>"
    "<key>transport type</key><integer size=\"32\">%u</integer><key>clock domain</key><integer size=\"32\">1</integer>"
    "<key>sample rate</key><integer size=\"64\">%llu</integer><key>io buffer frame size</key><integer size=\"32\">%u</integer>"
    "<key>allows auto route</key><true/>"
    "<key>%s latency</key><integer size=\"32\">%u</integer><key>%s safety offset</key><integer size=\"32\">%u</integer>"
    "<key>%s streams</key><array><dict>"
    "<key>stream ID</key><integer size=\"32\">%u</integer><key>starting channel</key><integer size=\"32\">1</integer>"
    "<key>terminal type</key><integer size=\"32\">%u</integer><key>buffer mapping options</key><integer size=\"32\">1</integer>"
    "<key>current format</key><dict><key>sample rate</key><integer size=\"64\">%llu</integer>%s</dict>"
    "<key>available formats</key><array><dict><key>min sample rate</key><integer size=\"64\">%llu</integer>"
    "<key>max sample rate</key><integer size=\"64\">%llu</integer>%s</dict></array>"
    "</dict></array>%s</dict>",
    kind->uid, kind->name, kind->uid, fourcc("bltn"), rate, AUDIO_RING_FRAMES, kind->direction, kind->latency, kind->direction, kind->offset,
    kind->direction, STREAM, kind->terminal, rate, format, rate, rate, format, controls);
  OSObject *object = length > 0 && static_cast<size_t>(length) < capacity ? OSUnserializeXML(text) : nullptr;
  IOFreeData(text, capacity);
  OSDictionary *properties = OSDynamicCast(OSDictionary, object);
  OSCollectionIterator *keys = properties ? OSCollectionIterator::withCollection(properties) : nullptr;
  while (auto *key = keys ? OSDynamicCast(OSSymbol, keys->getNextObject()) : nullptr) setProperty(key, properties->getObject(key));
  const bool done = keys != nullptr;
  OSSafeReleaseNULL(keys);
  OSSafeReleaseNULL(object);
  return done;
}

Gts7lAudioDevice *Gts7lAudioDevice::publish(IOService *provider, const Kind &kind, bool live) {
  auto *device = OSTypeAlloc(Gts7lAudioDevice);
  if (!device || !device->init()) { OSSafeReleaseNULL(device); return nullptr; }
  device->kind = &kind;
  device->live = live;
  device->ring = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, uint32_t(kIODirectionInOut) | kIOMemoryKernelUserShared, round_page(AUDIO_RING_FRAMES * kind.channels * sizeof(int16_t)), page_size);
  device->timer = thread_call_allocate(tick, device);
  device->filler = thread_call_allocate(fillTick, device);
  device->lock = IOLockAlloc();
  if (device->ring && device->timer && device->filler && device->lock && device->describe()) {
    bzero(device->samples(), device->ring->getLength());
    if (device->attach(provider)) {
      if (device->start(provider)) return device;
      device->detach(provider);
    }
  }
  OSSafeReleaseNULL(device);
  return nullptr;
}

void Gts7lAudioDevice::arm() { thread_call_enter_delayed(timer, audio_wrap_time(&clock, wrap + 1)); }

// 每走完一圈执行一次
void Gts7lAudioDevice::stamp() {
  if (!isIOEngineRunning()) return;
  auto *status = getIOEngineStatus();
  wrap = audio_wraps(&clock, mach_absolute_time());
  status->sampleTime = wrap * AUDIO_RING_FRAMES;
  status->hostTime = audio_wrap_time(&clock, wrap);
  if ((wrap & (wrap - 1)) == 0) {
    LOG("%s round %llu, client at %llu", kind->uid, wrap, kind == &microphone ? status->clientInput : status->clientOutput);
    if (live) logQuality("so far");
  }
  arm();
}

// 能继续录不等于录得好：最近 10 秒里实际来了多少声音，补了多少静音
void Gts7lAudioDevice::logQuality(const char *what) {
  IOLockLock(lock);
  const struct audio_share recent = audio_quality_recent(&quality);
  const uint32_t seconds = min(quality.count, AUDIO_QUALITY_SECONDS + 1), changes = quality.changes;
  IOLockUnlock(lock);
  if (seconds > 1) LOG("%s: quality %s: %u frames per second in the last %u s, %u.%u%% of it silence, changed %u times", kind->uid, what, recent.rate, seconds - 1, recent.silence / 10,
                       recent.silence % 10, changes);
}

// 麦克风断流时系统照样按时钟往前读，所以由定时器把前面的位置清零，不能等下一段声音到了才补
void Gts7lAudioDevice::fill() {
  const char *news = nullptr;
  IOLockLock(lock);
  if (feeding) {
    uint64_t next;
    const uint64_t now = audio_frames(&clock, mach_absolute_time());
    audio_feed_idle(&position, samples(), now, client());
    clock_interval_to_deadline(fillMilliseconds, kMillisecondScale, &next);
    thread_call_enter_delayed(filler, next);
    // 时好时坏时不逐次写，次数每翻一倍写一次
    if (audio_quality_check(&quality, &position, now) && !(quality.changes & (quality.changes - 1))) news = quality.poor ? "is POOR" : "is good again";
  }
  IOLockUnlock(lock);
  if (news) logQuality(news);
}

IOReturn Gts7lAudioDevice::startIOEngine() {
  if (isIOEngineRunning()) return kIOReturnSuccess;
  auto *status = getIOEngineStatus();
  if (!status) return kIOReturnNotReady;
  // 先清掉上一次录的，再让系统开始读
  IOLockLock(lock);
  clock_interval_to_absolutetime_interval(1, kSecondScale, &clock.ticks);
  clock.start = mach_absolute_time();
  if (live) audio_feed_start(&position, samples());
  quality = {};
  feeding = live;
  IOLockUnlock(lock);
  wrap = 0;
  status->sampleTime = 0;
  status->hostTime = clock.start;
  status->seed++;
  IOReturn result = IOAudio2Device::startIOEngine();
  LOG("%s started (%x), %llu ticks per second", kind->uid, result, clock.ticks);
  if (result != kIOReturnSuccess) {
    IOLockLock(lock);
    feeding = false;
    IOLockUnlock(lock);
    return result;
  }
  arm();
  if (live) { fill(); mic_listen(true); }
  return result;
}

IOReturn Gts7lAudioDevice::stopIOEngine() {
  if (live) mic_listen(false);
  thread_call_cancel(timer);
  IOLockLock(lock);
  feeding = false;
  const uint64_t frames = audio_frames(&clock, mach_absolute_time());
  const struct audio_feed f = position;
  const struct audio_share total = audio_quality_total(&quality, &position, frames);
  const uint32_t worst = quality.worst;
  IOLockUnlock(lock);
  thread_call_cancel(filler);
  LOG("%s stopped after %llu frames, %u jumps", kind->uid, frames, f.jumps);
  // 没有断流时后三项都是 0。behind 是停下时声音落后时钟多少帧，录得越久变得越多说明两边的时钟不一致
  if (live) LOG("%s: %llu frames recorded, %llu silent, %llu late, %llu surplus, %lld behind the clock", kind->uid, f.placed, f.silent, f.late, f.surplus,
                f.running ? static_cast<int64_t>(frames - f.next) : 0);
  if (live) LOG("%s: quality in all: %u frames per second since the first sound, %u.%u%% of it silence, at worst %u.%u%% of 10 s", kind->uid, total.rate, total.silence / 10,
                total.silence % 10, worst / 10, worst % 10);
  // 正常时间隔十几毫秒，后两项都是 0。exposed 不是 0 说明清零来得太晚，系统可能读到了一圈以前的声音
  if (live) LOG("%s: clearing at most %llu ms apart, %llu frames hushed, %llu exposed, system last read up to %llu", kind->uid, f.slowest / (AUDIO_RATE / 1000), f.hushed, f.exposed, f.read);
  return IOAudio2Device::stopIOEngine();
}

namespace {
Gts7lAudioDevice *input;
void deliver(void *, const int16_t *samples, uint32_t frames) { if (input) input->feed(samples, frames); }

void run(void *, wait_result_t) {
  uint32_t tone = 0, output = 0, level = 0;
  PE_parse_boot_argn("gts7l-audio", &tone, sizeof(tone));
  PE_parse_boot_argn("gts7l-audio-out", &output, sizeof(output));
  PE_parse_boot_argn("gts7l-mic", &level, sizeof(level));
  const bool live = mic_prepare(level, deliver, nullptr);
  if (!live && !tone && !output) return;
  OSReturn status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOAudio2Family");
  if (status != kOSReturnSuccess) { LOG("IOAudio2Family unavailable (%x)", status); return; }
  IOService *platform = IOService::getPlatform();
  if (live || tone) {
    input = Gts7lAudioDevice::publish(platform, microphone, live);
    if (input && !live) audio_fill_tone(input->samples(), 8000);
    LOG("microphone %s%s", input ? "published" : "FAILED", live ? "" : ", test tone");
  } else LOG("no microphone, gts7l-mic=%u", level);
  // 输出端不依赖麦克风
  if (output) LOG("silent speaker %s", Gts7lAudioDevice::publish(platform, speaker, false) ? "published" : "FAILED");
}
}  // namespace

// 由 Gts7lPlatform 在 bsd_init 里调用
extern "C" void gts7l_audio_start(void) {
  thread_t thread;
  if (kernel_thread_start(run, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
