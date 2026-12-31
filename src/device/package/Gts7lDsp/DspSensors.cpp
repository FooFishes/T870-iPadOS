// SPDX-License-Identifier: MIT
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/clock.h>
#include "../Common/SmmuBank.h"
#include "DspSensors.h"
#include "DspWords.h"
#include "RemoteCalls.h"
#include "SensorControl.h"
#include "SensorMessages.h"

#define LOG(format, ...) IOLog("Gts7lDsp: " format "\n", ##__VA_ARGS__)

// 传感器的配置由 scripts/build-gts7l-dsp.py 从平板自己的分区备份里放进来，仓库里没有
extern "C" const uint8_t gts7l_dsp_files_start[], gts7l_dsp_files_end[];

// 由 Gts7lMotion 提供，见它的 MotionSample.h：种类、三个 float 的二进制内容、测量时的 mach_absolute_time。
extern "C" void gts7l_motion_sample(int kind, const uint32_t value[3], uint64_t time);
// 系统希望每隔多少微秒收到一个读数，0 表示没有程序需要
extern "C" uint32_t gts7l_motion_interval(int kind);

namespace dsp {
namespace {
// ---- 和传感器处理器共用的内存 ----

// 它经过系统的 SMMU 访问内存，编号 0x541（设备树 qcom,msm_fastrpc_compute_cb10）。告诉它的地址在第 32 位以上带着编号的序号 1
constexpr uint16_t stream = 0x541;
constexpr uint64_t windowBus = 0x10000000, streamPart = 1ull << 32;
constexpr uint32_t callBytes = 0x20000, calls = 4, heapBytes = 4 << 20, windowBytes = calls * callBytes + heapBytes, tableBytes = 0x10000;
constexpr unsigned firstBank = 20, addressSpaceId = 0x1e;
IOBufferMemoryDescriptor *windowMemory, *tableMemory;
uint8_t *window;
uint32_t heapUsed;
SmmuBank bank;

bool registerStream() {
  int tried = 0;
  for (int entry = static_cast<int>(bank.entries) - 1; entry >= 0 && tried < 6; entry--) {
    if (bank.smr[entry] & (GPU_SMR_VALID | 0x7fff)) continue;
    tried++;
    const bool placed = bank.attach(static_cast<unsigned>(entry), gpu_smr(stream, 0));
    LOG("SMMU entry %d: stream %x -> bank %u %s", entry, stream, bank.number, placed ? "accepted" : "refused");
    if (placed) return true;
  }
  return false;
}
bool openStream(const ArmSmmu4KConfig *config, const ArmSmmu4KResult *tables) {
  if (!bank.readTable()) return false;
  LOG("SMMU control %08x, %u entries", bank.smmu.read(0), bank.entries);
  for (unsigned i = 0; i < bank.entries; i++)
    if (gpu_smr_overlaps(bank.smr[i], stream, 0)) { LOG("SMMU stream %x is taken by entry %u: %08x %08x", stream, i, bank.smr[i], bank.s2cr[i]); return false; }
  const bool ready = bank.program(config, tables, firstBank, addressSpaceId);
  LOG("SMMU bank %u: status %d phase %u", bank.number, bank.status, bank.result.phase);
  return ready && registerStream();
}
bool openWindow() {
  static ArmSmmu4KConfig config;
  static ArmSmmu4KResult result;
  if (window) return true;
  constexpr auto common = static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMapWriteCombineCache);
  windowMemory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, common, windowBytes, PAGE_SIZE);
  tableMemory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, common | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous), tableBytes, PAGE_SIZE);
  constexpr size_t most = windowBytes / PAGE_SIZE;
  auto *ranges = static_cast<ArmSmmu4KRange *>(IOMallocZeroData(most * sizeof(ArmSmmu4KRange)));
  size_t count = 0;
  IOByteCount length = 0;
  const uint64_t tables = tableMemory ? tableMemory->getPhysicalSegment(0, &length, kIOMemoryMapperNone) : 0;
  bool ok = windowMemory && ranges && tables && length >= tableBytes;
  // 两边都不用缓存，这样不必关心它和处理器的缓存是否一致
  for (IOByteCount at = 0; ok && at < windowBytes; at += length) {
    const uint64_t physical = windowMemory->getPhysicalSegment(at, &length, kIOMemoryMapperNone);
    if (!physical || !length || count == most) { ok = false; break; }
    length = min(length, windowBytes - at);
    ranges[count++] = {windowBus + at, physical, length, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 3};
  }
  if (!ok) { LOG("no memory for calls"); return false; }
  bzero(windowMemory->getBytesNoCopy(), windowBytes);
  config = {32, 36, tables, windowBytes / 4096};
  auto *words = static_cast<uint64_t *>(tableMemory->getBytesNoCopy());
  for (uint32_t i = 0; i < tableBytes / 8; i++) const_cast<volatile uint64_t *>(words)[i] = 0;
  const ArmSmmu4KStatus status = ArmSmmu4KBuild(&config, ranges, count, words, tableBytes / 4096, &result);
  barrier();
  IOFreeData(ranges, most * sizeof(ArmSmmu4KRange));
  LOG("memory for calls: %u KiB in %zu pieces, tables status %d", windowBytes >> 10, count, status);
  if (status != ArmSmmu4KSuccess) return false;
  gts7l_smmu_lock();
  ok = openStream(&config, &result);
  gts7l_smmu_unlock();
  if (ok) window = static_cast<uint8_t *>(windowMemory->getBytesNoCopy());
  return ok;
}
void logFaults() {
  if (!bank.offset) return;
  LOG("SMMU bank fault %08x at %llx, reason %08x; global fault %08x at %08x%08x, %08x", bank.fault(), bank.faultAddress(), bank.faultReason(), bank.smmu.read(0x48),
      bank.smmu.read(0x44), bank.smmu.read(0x40), bank.smmu.read(0x50));
}

// ---- 调用传感器处理器 ----

constexpr uint32_t ourProcess = 100;             // 任意编号，它用来区分调用者
constexpr uint32_t busyWait = 10000, forever = 0;
constexpr int32_t noPlace = -1000, tooLong = -1001, notSent = -1002, noAnswer = -1003, processGone = -1004;   // 我们自己的错误编号，其余的都是它的回答
struct Call { bool used, done, abandoned; int32_t result; } slots[calls];   // abandoned：不再等了，但它可能还会写这块内存
DspChannel *rpc;
IOLock *slotLock;
bool lost;                                       // 传感器进程停了，还没有重新连接。由 slotLock 保护

// 传感器进程停了：它欠的回答不会来了，也不会再写我们的内存
void processLost() {
  IOLockLock(slotLock);
  lost = true;
  IOLockWakeup(slotLock, &lost, false);
  for (Call &call : slots) {
    if (call.abandoned) call = {};
    else if (call.used && !call.done) { call.done = true; call.result = processGone; IOLockWakeup(slotLock, &call, false); }
  }
  IOLockUnlock(slotLock);
}

void replied(void *, const void *data, size_t size) {
  uint64_t context;
  int32_t result;
  if (!rpc_reply(static_cast<const uint8_t *>(data), size, &context, &result)) return;
  const uint64_t slot = (context >> 4 & 255) - 1;
  IOLockLock(slotLock);
  if (slot < calls && slots[slot].used) { slots[slot].result = result; slots[slot].done = true; IOLockWakeup(slotLock, &slots[slot], false); }
  else LOG("reply for an unknown call %llx", context);
  IOLockUnlock(slotLock);
}
// 在 domain（它的某个进程）里调用一个函数，等到返回。kernel 表示由系统而不是某个程序发出，只用于连接进程和增加内存
int32_t invoke(uint32_t domain, bool kernel, uint32_t handle, uint32_t scalars, const rpc_argument *arguments, unsigned milliseconds) {
  unsigned slot = 0;
  IOLockLock(slotLock);
  const bool absent = lost;
  while (slot < calls && slots[slot].used) slot++;
  if (slot < calls && !absent) slots[slot] = {true, false, false, 0};
  IOLockUnlock(slotLock);
  if (absent) return processGone;
  if (slot == calls) return noPlace;
  uint8_t *memory = window + slot * callBytes, message[RPC_MESSAGE];
  const uint64_t bus = (windowBus + slot * callBytes) | streamPart;
  const size_t bytes = rpc_pack(memory, callBytes, bus, scalars, arguments);
  int32_t result = tooLong;
  bool finished = true;
  if (bytes) {
    rpc_message(message, kernel ? 0 : ourProcess, 1 + slot, (slot + 1) << 4 | domain, handle, scalars, rpc_inputs(scalars) + rpc_outputs(scalars) ? bus : 0, bytes);
    barrier();
    if (!dsp_send(rpc, message, sizeof message)) result = notSent;
    else {
      IOLockLock(slotLock);
      while (!slots[slot].done) {
        AbsoluteTime deadline;
        clock_interval_to_deadline(milliseconds == forever ? 60000 : milliseconds, kMillisecondScale, &deadline);
        if (IOLockSleepDeadline(slotLock, &slots[slot], deadline, THREAD_UNINT) == THREAD_TIMED_OUT && milliseconds != forever) break;
      }
      finished = slots[slot].done;
      slots[slot].abandoned = !finished;
      result = finished ? slots[slot].result : noAnswer;
      IOLockUnlock(slotLock);
    }
  }
  if (finished && !result) { barrier(); rpc_unpack(memory, scalars, arguments); }
  // 没有等到回答时，它以后还可能写这块内存，不再使用
  if (finished) { IOLockLock(slotLock); slots[slot].used = false; IOLockUnlock(slotLock); }
  else { LOG("call %x of handle %x: no answer", scalars, handle); logFaults(); }
  return result;
}

int growHeap(void *, uint64_t bytes, uint64_t *address) {
  const uint64_t size = (bytes + 0xffff) & ~0xffffull;
  if (!bytes || size > heapBytes - heapUsed) return 2;
  uint8_t request[24] = {}, pages[16], answer[8];
  dsp_put32(request, ourProcess);
  dsp_put32(request + 4, 0x1000);
  dsp_put32(request + 16, sizeof pages);
  dsp_put64(pages, (windowBus + calls * callBytes + heapUsed) | streamPart);
  dsp_put64(pages + 8, size);
  heapUsed += static_cast<uint32_t>(size);
  const rpc_argument arguments[] = {{request, sizeof request}, {pages, sizeof pages}, {answer, sizeof answer}};
  const int32_t result = invoke(RPC_SENSORS, true, RPC_PROCESS, rpc_scalars(4, 2, 1), arguments, busyWait);
  *address = result ? 0 : dsp_get64(answer);
  LOG("sensors: %llu KiB more memory: %d", size >> 10, result);
  return result;
}

// ---- 文件服务 ----

dsp_files *files;
remote_calls remote;
constexpr uint32_t nestedBytes = 0xc000;          // 一次请求最多带多少内容，见过的最大一次写入约 13 KB

void *resize(void *, void *old, size_t before, size_t after) {
  void *data = after ? IOMallocData(after) : nullptr;
  if (data && old) memcpy(data, old, before < after ? before : after);
  if ((data || !after) && old) IOFreeData(old, before);
  return data;
}
bool detailed;                                    // gts7l-dsp=9
uint64_t servedSince;                             // 传感器进程开始要文件的时间
unsigned notes;
void note(void *, const char *what, const char *name, int result) {
  // 每次启动会打开很多文件。平时只写出错的；2 是文件不存在，登记表第一次总是这样
  if ((detailed || (result && result != 2)) && __atomic_fetch_add(&notes, 1, __ATOMIC_RELAXED) < 600) LOG("sensors: %s %s: %d", what, name, result);
}
void print(void *, const char *line) { LOG("sensors say: %s", line); }

// 回答请求，直到连接不能用为止
void answerRequests(uint8_t *request, uint8_t *answer) {
  int32_t result = -1, answered = 0;
  uint32_t context = 0, served = 0, failures = 0;
  for (;;) {
    uint8_t numbers[16], replies[16];
    dsp_put32(numbers, context); dsp_put32(numbers + 4, static_cast<uint32_t>(result)); dsp_put32(numbers + 8, static_cast<uint32_t>(answered)); dsp_put32(numbers + 12, nestedBytes);
    // 交回上一个请求的结果，取下一个。没有请求时一直等
    const rpc_argument arguments[] = {{numbers, 16}, {answer, static_cast<uint32_t>(answered)}, {replies, 16}, {request, nestedBytes}};
    const int32_t status = invoke(RPC_SENSORS, false, RPC_LISTENER, rpc_scalars(4, 2, 2), arguments, forever);
    if (status) {
      LOG("sensors: next request failed: %d after %u requests", status, served);
      if (++failures == 3 || status == processGone) break;
      result = status; answered = 0;
      IOSleep(100);
      continue;
    }
    failures = 0;
    context = dsp_get32(replies);
    const uint32_t handle = dsp_get32(replies + 4), scalars = dsp_get32(replies + 8), wanted = dsp_get32(replies + 12);
    rpc_argument nested[RPC_ARGUMENTS];
    answered = 0;
    if (!served++) LOG("sensors: first request: handle %x, call %x", handle, scalars);
    if (wanted > nestedBytes || (answered = rpc_nested(request, wanted, scalars, nested, answer, nestedBytes)) < 0) {
      LOG("sensors: request %x of handle %x has %u bytes, refused", scalars, handle, wanted);
      result = 14; answered = 0;
      continue;
    }
    result = remote_call(&remote, handle, scalars, nested);
    if (result) answered = 0;
  }
  LOG("sensors: the file service stopped");
}

bool connect(Link *link);
bool connected;                                   // 第一次连接的结果，由 startFileServer 写好以后才启动 serve
void serve(void *context, wait_result_t) {
  auto *link = static_cast<Link *>(context);
  auto *request = static_cast<uint8_t *>(IOMallocData(nestedBytes)), *answer = static_cast<uint8_t *>(IOMallocData(nestedBytes));
  if (!request || !answer) return;
  for (;; connected = true) {
    if (connected) {
      answerRequests(request, answer);
      // 进程还在时不能重新连接：它仍用着分给它的内存。只有它停过，才从头来一次
      IOLockLock(slotLock);
      while (!lost) IOLockSleep(slotLock, &lost, THREAD_UNINT);
      IOLockUnlock(slotLock);
      LOG("sensors: the sensor process stopped, waiting for it to start again");
    }
    for (unsigned pause = 1000; !link->failed; pause = min(pause * 2, 60000u)) {
      // 先清除 lost 再看状态：它这时又停了的话，processLost 会重新设上
      for (;;) {
        IOLockLock(slotLock);
        lost = false;
        IOLockUnlock(slotLock);
        if (link->failed || __atomic_load_n(&link->processState, __ATOMIC_ACQUIRE) == PROCESS_UP) break;
        IOSleep(500);
      }
      heapUsed = 0;
      dsp_files_close(files);
      if (connect(link)) break;
      IOSleep(pause);
    }
    if (link->failed) return;
  }
}
// 重复一步，直到它回答 0。传感器进程比系统晚就绪，在那以前它会拒绝；Android 的 sscrpcd 失败后隔 25 毫秒重来。
// 没有回答的调用以后还占着一块内存，所以只再试一次
template <typename Step> bool untilAccepted(const char *what, Step step) {
  int32_t result = 0, before = 0;
  unsigned tries = 0, unanswered = 0;
  const uint64_t start = mach_absolute_time();
  while (tries < 200 && unanswered < 2) {
    result = step();
    tries++;
    if (!result || result == processGone) break;
    if (tries == 1 || result != before) LOG("sensors: %s: %d at try %u", what, result, tries);
    before = result;
    if (result >= noAnswer && result <= noPlace) unanswered++;
    IOSleep(100);
  }
  uint64_t ns;
  absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
  LOG("sensors: %s: %s, %d after %u tries, %u ms", what, result ? "GIVEN UP" : "done", result, tries, static_cast<unsigned>(ns / 1000000));
  return !result;
}

// 连接已经在运行的传感器进程。先等它报告就绪，但只等一小会儿：它可能要拿到我们的文件以后才算就绪，所以时间到了也去连接
bool connect(Link *link) {
  const unsigned waited = link->waitProcess(1000);
  LOG("sensors: the sensor process is %s after %u ms", process_state_name(link->processState), waited);
  uint8_t process[4], words[16], error[REMOTE_ERROR], numbers[8];
  char name[] = "adsp_default_listener";
  dsp_put32(process, ourProcess);
  const rpc_argument attach[] = {{process, 4}};
  if (!untilAccepted("attach to the sensor process", [&] { return invoke(RPC_SENSORS, true, RPC_PROCESS, rpc_scalars(0, 1, 0), attach, busyWait); })) return false;
  // 打开 adsp_default_listener 并登记，它才会把请求发过来
  rpc_argument open[4];
  remote_open_arguments(open, words, name, error);
  // 调用本身成功以后，words 里还有打开的结果
  if (!untilAccepted("open the listener", [&] {
        const int32_t called = invoke(RPC_SENSORS, false, RPC_CONTROL, rpc_scalars(0, 2, 2), open, busyWait);
        return called ? called : static_cast<int32_t>(dsp_get32(words + 12));
      })) return false;
  const uint32_t handle = dsp_get32(words + 8);
  if (!untilAccepted("register", [&] { return invoke(RPC_SENSORS, false, handle, rpc_scalars(0, 0, 0), nullptr, busyWait); })) return false;
  dsp_put32(numbers, handle);
  dsp_put32(numbers + 4, REMOTE_ERROR);
  const rpc_argument close[] = {{numbers, 8}, {words, 4}, {error, REMOTE_ERROR}};
  invoke(RPC_SENSORS, false, RPC_CONTROL, rpc_scalars(1, 1, 2), close, busyWait);
  if (!untilAccepted("start the listener", [&] { return invoke(RPC_SENSORS, false, RPC_LISTENER, rpc_scalars(3, 0, 0), nullptr, busyWait); })) return false;
  servedSince = mach_absolute_time();
  return true;
}
}  // namespace

bool startFileServer(Link *link) {
  if (rpc) return true;
  detailed = link->verbose;
  static const struct glink_need need[] = {{0x40, 0x40}};            // 设备树的 qcom,intents
  files = static_cast<dsp_files *>(IOMallocZeroData(sizeof(dsp_files)));
  slotLock = IOLockAlloc();
  if (!files || !slotLock) return false;
  files->resize = resize;
  files->note = note;
  const int count = dsp_files_load(files, gts7l_dsp_files_start, static_cast<size_t>(gts7l_dsp_files_end - gts7l_dsp_files_start));
  LOG("sensors: %d configuration files", count);
  if (count <= 0) return false;
  dsp_files_add(files, "/mnt/vendor/persist/sensors/registry/registry", nullptr, 0);
  remote = {nullptr, files, growHeap, print, note};
  if (!openWindow()) return false;
  rpc = link->open("fastrpcglink-apps-dsp", need, 1, replied, nullptr);
  if (!rpc) return false;
  link->processLost = processLost;
  if (!(connected = connect(link))) LOG("sensors: not connected to the sensor process, trying again later");
  return startThread(serve, link);
}

// ---- 传感器 ----

namespace {
enum class Stage { looking, found, ready };
struct Sensor {
  const char *type;
  int kind;                                    // Gts7lMotion 的种类，-1 表示只在测试时读，不交给系统
  uint32_t testHertz, port;                    // 测试时没有程序需要也用这个采样率
  bool onChange;                               // 有变化时才报告，采样率只表示开着
  int state;                                   // Stage，用 stage() 和 become() 读写。control 队的线程看到 looking 时写好 id，再改成 found；其余的由 look() 改
  struct sensor_search search;                 // 只由 look() 使用
  sensor_id id;
  struct sensor_control control;               // 采样率，由 controlLock 保护
  uint64_t heard;                              // 最后一个读数到达的时间。排队时就记下，后面的处理堵住时也知道它仍在采样
  uint64_t heardBefore;                        // 只由 look() 使用
  uint64_t since;                              // 这以前到达的属于上一个传感器进程，不要
  bool sampling;                               // 上一次写进日志的是在采样，用来说明后来真的停了
  uint32_t samples, errors, missed;            // missed：来不及处理，丢了几份报告
  struct sensor_sample last;                   // 只由 events 队的线程写
  Stage stage() const { return static_cast<Stage>(__atomic_load_n(&state, __ATOMIC_ACQUIRE)); }
  void become(Stage next) { __atomic_store_n(&state, static_cast<int>(next), __ATOMIC_RELEASE); }
};
Sensor sensors[] = {
  {"accel", 0, 50, 0x4001, false}, {"gyro", 1, 50, 0x4002, false}, {"mag", 2, 25, 0x4003, false},
  {"ambient_light", 3, 5, 0x4004, true}, {"ambient_light_sub", -1, 5, 0x4005, true},
};
IOLock *controlLock;                           // control 队的线程会取它，所以持有它时不能发消息
// 光线传感器 VEML3235（主、副两颗）的三个数：照度（勒克斯，舍去小数），ALS 通道和 WHITE 通道的原始计数（0x05、0x04 号寄存器）。
// 照度由固件用两个通道算出，已经考虑增益，没有扣除屏幕的光。采样间隔由固件决定，约三分之一秒，没有变化也会报告
constexpr unsigned sensorCount = sizeof sensors / sizeof sensors[0];
Link *sensorLink;
struct qrtr_service sensorService;
uint32_t transaction;
struct sensor_clock sensorClock;               // 只在 events 队的线程里使用
int sensorsAwake;

uint64_t milliseconds(uint64_t absolute) {
  uint64_t ns;
  absolutetime_to_nanoseconds(absolute, &ns);
  return ns / 1000000;
}
unsigned elapsed() { return static_cast<unsigned>(milliseconds(mach_absolute_time() - servedSince)); }

uint32_t nextTransaction() { return __atomic_add_fetch(&transaction, 1, __ATOMIC_RELAXED) & 0xffff; }
constexpr size_t requestMost = 256;
bool ask(Sensor &s, const sensor_id &id, uint32_t message, const uint8_t *payload, size_t bytes, uint32_t number = nextTransaction()) {
  uint8_t request[requestMost];
  const size_t length = sensor_request(request, sizeof request, number, &id, message, payload, bytes);
  return length && sensorLink->sendTo(sensorService, s.port, request, length);
}

void failedOnce(Sensor &s) { __atomic_fetch_add(&s.errors, 1, __ATOMIC_RELAXED); }
// 读数来得及处理时一份不少。来不及时最老的会丢掉，这里说明缺了一段；光线只看最新的，换成新的不算丢
void noteGap(Sensor &s, uint32_t missed) {
  if (!missed) return;
  const uint32_t before = s.missed, all = __atomic_add_fetch(&s.missed, missed, __ATOMIC_RELAXED);
  // 总数每翻一倍写一次
  if ((before ^ all) > before) LOG("sensors: %s: gap, %u reports lost before this one, %u in all", s.type, missed, all);
}

struct Arrival { Sensor &s; uint64_t time; };
void onEvent(void *context, const sensor_event *event) {
  Sensor &s = static_cast<Arrival *>(context)->s;
  const uint64_t arrived = static_cast<Arrival *>(context)->time;
  if (event->message == SENSOR_SAMPLE) {
    struct sensor_sample sample;
    if (!sensor_sample(event->payload, event->bytes, &sample)) { failedOnce(s); return; }
    const uint32_t value[3] = {sample.bits[0], sample.count > 1 ? sample.bits[1] : 0, sample.count > 2 ? sample.bits[2] : 0};
    uint64_t came, time;
    absolutetime_to_nanoseconds(arrived, &came);
    nanoseconds_to_absolutetime(sensor_time(&sensorClock, came, sensor_nanoseconds(event->ticks)), &time);
    if (s.kind >= 0) gts7l_motion_sample(s.kind, value, time);
    // 光线变化超过八分之一时马上写进日志，可以和屏幕的变化对照
    const int32_t before = sensor_milli(s.last.bits[1]), now = sensor_milli(value[1]), change = now > before ? now - before : before - now;
    const uint32_t samples = __atomic_fetch_add(&s.samples, 1, __ATOMIC_RELAXED);
    if (detailed && s.onChange && samples && change > before / 8) LOG("sensors: %s changed: %d %d %d /1000", s.type, sensor_milli(value[0]), now, sensor_milli(value[2]));
    s.last = sample;
    if (!samples) LOG("sensors: %s: first sample %d %d %d /1000", s.type, sensor_milli(value[0]), sensor_milli(value[1]), sensor_milli(value[2]));
    return;
  }
  if (event->id.low == sensor_directory.low && event->message == SENSOR_FOUND) {
    char type[32];
    sensor_id ids[SENSOR_FOUND_MOST];
    const unsigned count = sensor_found(event->payload, event->bytes, type, sizeof type, ids);
    if (count && s.stage() == Stage::looking) {
      LOG("sensors: %s: %u found after %u ms, %u bytes written to the registry", type, count, elapsed(), files ? files->written : 0);
      s.id = ids[0];
      s.become(Stage::found);
      wakeThread(&sensorsAwake);
    } else if (detailed) LOG("sensors: %s: %u found", type, count);
    return;
  }
  if (event->message == SENSOR_ATTRIBUTES) {
    struct sensor_attributes a;
    if (!sensor_attributes(event->payload, event->bytes, &a)) return;
    LOG("sensors: %s is %s by %s, available %d, stream %d, %u rates up to %d mHz", s.type, a.name, a.vendor, a.available, a.stream, a.rates, a.rates ? sensor_milli(a.rateBits[a.rates - 1]) : 0);
    return;
  }
  if (event->message == SENSOR_ERROR) {
    failedOnce(s);
    IOLockLock(controlLock);
    sensor_control_error(&s.control, milliseconds(arrived));
    IOLockUnlock(controlLock);
    LOG("sensors: %s: error %u", s.type, sensor_error(event->payload, event->bytes));
    return;
  }
  if (event->message != SENSOR_CONFIGURED) LOG("sensors: %s: message %u, %zu bytes", s.type, event->message, event->bytes);
}
// 持有锁时运行，见 DspLink.h。光线只关心最新的，其余的读数要连续
enum message_kind sortPacket(void *context, const struct qrtr_packet *packet, uint64_t arrived) {
  Sensor &s = *static_cast<Sensor *>(context);
  const enum sensor_content content = sensor_content(packet->data, packet->size);
  if (content == SENSOR_NO_SAMPLES) return MESSAGE_CONTROL;
  __atomic_store_n(&s.heard, arrived, __ATOMIC_RELAXED);
  return content == SENSOR_MIXED ? MESSAGE_KEPT : s.onChange ? MESSAGE_LATEST : MESSAGE_ORDERED;
}
void onPacket(void *context, const struct qrtr_packet *packet, const Delivery &d) {
  Sensor &s = *static_cast<Sensor *>(context);
  qmi_message m;
  noteGap(s, d.missed);
  if (d.arrived < __atomic_load_n(&s.since, __ATOMIC_ACQUIRE)) return;
  if (!qmi_read(packet->data, packet->size, &m)) return;
  if (m.kind == QMI_RESPONSE) {
    const int result = qmi_result(&m);
    IOLockLock(controlLock);
    const bool rate = sensor_control_result(&s.control, m.transaction, !result, milliseconds(d.arrived));
    const uint32_t asked = s.control.asked, failures = s.control.failures;
    IOLockUnlock(controlLock);
    if (result && rate) LOG("sensors: %s: %u Hz refused: %d, failure %u, trying again later", s.type, asked, result, failures);
    else if (result) LOG("sensors: %s: request refused: %d", s.type, result);
    return;
  }
  if (m.kind != QMI_INDICATION || (m.id != SENSOR_REPORT_SMALL && m.id != SENSOR_REPORT_LARGE)) return;
  Arrival arrival = {s, d.arrived};
  if (sensor_report(m.fields, m.size, onEvent, &arrival) < 0) failedOnce(s);
}

uint32_t load(const uint32_t &value) { return __atomic_load_n(&value, __ATOMIC_RELAXED); }

// 系统的要求随时会变，每秒看一次。没有程序需要时让传感器停下，它和 SLPI 都可以休息
void adjust(Sensor &s) {
  uint32_t wanted = s.kind < 0 ? 0 : sensor_hertz(gts7l_motion_interval(s.kind));
  if (wanted ? s.onChange : detailed) wanted = s.testHertz;
  static constexpr const char *problems[] = {"", "no answer", "samples still arrive after it was stopped", "no samples"};
  const uint64_t now = milliseconds(mach_absolute_time()), heard = __atomic_load_n(&s.heard, __ATOMIC_RELAXED);
  enum sensor_problem problem;
  IOLockLock(controlLock);
  sensor_control &c = s.control;
  if (heard != s.heardBefore) { s.heardBefore = heard; sensor_control_sample(&c, milliseconds(heard)); }
  const uint32_t before = c.hertz, last = c.asked;
  const bool due = sensor_control_due(&c, wanted, !s.onChange, now, &problem), again = c.failures && last == wanted;
  const uint32_t failures = c.failures, number = due ? nextTransaction() : 0;
  if (due) sensor_control_ask(&c, wanted, number, now);
  const bool stopped = !c.hertz && !c.doubtful && now > c.confirmedAt + 2000 && now > c.sampledAt + 2000;
  IOLockUnlock(controlLock);
  if (problem) LOG("sensors: %s: %u Hz: %s, failure %u", s.type, last, problems[problem], failures);
  if (s.sampling && stopped) { s.sampling = false; LOG("sensors: %s: has stopped, %u samples so far, %u reports lost", s.type, load(s.samples), load(s.missed)); }
  if (!due) return;

  if (wanted) s.sampling = true;
  uint8_t payload[8];
  const bool sent = !wanted ? ask(s, s.id, SENSOR_DISABLE, nullptr, 0, number)
                  : s.onChange ? ask(s, s.id, SENSOR_ON_CHANGE, nullptr, 0, number)
                  : ask(s, s.id, SENSOR_STREAM, payload, sensor_rate_payload(payload, sizeof payload, wanted), number);
  if (!sent) {
    IOLockLock(controlLock);
    sensor_control_result(&c, number, false, now);
    IOLockUnlock(controlLock);
  }
  LOG("sensors: %s: %u -> %u Hz%s%s", s.type, before, wanted, again ? ", again" : "", sent ? "" : ", not sent");
}

// 服务第一次出现，或者重新启动过：以前的订阅都不在了，重新查找传感器，再按系统现在的要求请求
void restart() {
  for (Sensor &s : sensors) {
    IOLockLock(controlLock);
    s.control = {};
    IOLockUnlock(controlLock);
    s.search = {};
    s.heardBefore = __atomic_load_n(&s.heard, __ATOMIC_RELAXED);
    __atomic_store_n(&s.since, mach_absolute_time(), __ATOMIC_RELEASE);        // 还排着的旧报告不再使用
    __atomic_store_n(&s.samples, 0, __ATOMIC_RELAXED);                         // 恢复以后再写一次“first sample”
    s.become(Stage::looking);
  }
}

// 有问题没有发出去时，每秒看一眼对方是不是又收得下了，是的话马上再问。只看公共内存，不发送。
// 没有看到过收不下的时候，失败是别的原因，仍按 sensor_search 的间隔等
bool sendingStopped, sawFull;                  // 只由 look() 使用
void checkSending(uint64_t now) {
  if (!sendingStopped) return;
  if (!sensorLink->canSend(requestMost)) { sawFull = true; return; }
  if (!sawFull) return;
  sendingStopped = sawFull = false;
  for (Sensor &s : sensors) sensor_search_resumed(&s.search, now);
}
// 发出查找或者属性请求以后调用
bool noteSending(Sensor &s, bool sent, uint64_t now) {
  if (sent) { sensor_search_sent(&s.search, now); return true; }
  if (sensor_search_unsent(&s.search, now)) LOG("sensors: cannot ask for %s, %u times in a row", s.type, s.search.unsent);
  sendingStopped = true;
  checkSending(now);
  return false;
}

// 传感器可能很晚才就绪，所以一直找下去，只是越来越少问
void search(Sensor &s) {
  uint8_t payload[64];
  int missing;
  const uint64_t now = milliseconds(mach_absolute_time());
  const bool due = sensor_search_due(&s.search, now, &missing);
  if (missing) { LOG("sensors: no %s after a minute, still looking now and then", s.type); logSensorSupply("a minute later"); }
  if (due) noteSending(s, ask(s, sensor_directory, SENSOR_FIND_REQUEST, payload, sensor_find_payload(payload, sizeof payload, s.type)), now);
}
void describe(Sensor &s) {
  const uint64_t now = milliseconds(mach_absolute_time());
  if (!sensor_search_blocked(&s.search, now) && noteSending(s, ask(s, s.id, SENSOR_ATTRIBUTES_REQUEST, nullptr, 0), now)) s.become(Stage::ready);
}

void look(void *, wait_result_t) {
  // 第一次启动时它要先整理登记表，可能要十几秒
  struct qrtr_service found = {};
  for (unsigned i = 0; i < 600 && !sensorLink->findService(SENSOR_SERVICE, &found); i++) IOSleep(100);
  if (!found.service) LOG("sensors: service %u did not appear, %u bytes written to the registry", SENSOR_SERVICE, files ? files->written : 0);
  for (Sensor &s : sensors) sensorLink->listen(s.port, sortPacket, onPacket, &s);
  uint32_t shown[sensorCount] = {};
  for (;;) {
    found = {};
    sensorLink->findService(SENSOR_SERVICE, &found);
    if (found.serial != sensorService.serial) {
      if (sensorService.service) LOG("sensors: the sensor service %s", found.service ? "started again" : "is gone");
      else logSensorSupply("with the sensor service");
      sensorService = found;
      restart();
      bzero(shown, sizeof shown);
    }
    if (!sensorService.service) { pauseThread(&sensorsAwake, 1000); continue; }
    checkSending(milliseconds(mach_absolute_time()));
    for (Sensor &s : sensors) {
      if (s.kind < 0 && !detailed) continue;
      if (s.stage() == Stage::looking) search(s);
      if (s.stage() == Stage::found) describe(s);
      if (s.stage() == Stage::ready) adjust(s);
    }
    for (unsigned i = 0; detailed && i < sensorCount; i++) {
      const Sensor &s = sensors[i];
      const uint32_t samples = load(s.samples);
      if (samples == shown[i]) continue;
      LOG("sensors: %s %d %d %d /1000, status %u, %u samples (+%u), %u errors", s.type, sensor_milli(s.last.bits[0]), s.last.count > 1 ? sensor_milli(s.last.bits[1]) : 0,
          s.last.count > 2 ? sensor_milli(s.last.bits[2]) : 0, s.last.status, samples, samples - shown[i], load(s.errors));
      shown[i] = samples;
    }
    pauseThread(&sensorsAwake, 1000);
  }
}
}  // namespace

bool startSensors(Link *link) {
  if (sensorLink) return true;
  if (!controlLock && !(controlLock = IOLockAlloc())) return false;
  sensorLink = link;
  return startThread(look, nullptr);
}
}  // namespace dsp
