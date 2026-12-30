// 真正的 DspSensors.cpp 对着一个模仿的传感器进程：它会拒绝请求、不回答、停掉又重新启动。通道、SMMU 和内核函数都是假的
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>
#include "sensors_fakes.h"
#include "../DspSensors.h"
#include "../DspWords.h"
#include "../FastRpc.h"
#include "../SensorMessages.h"
#include "check.h"
#define exit _Exit                                 // 没有通过时还有线程在运行

// 一个文件的文件包：路径长度、内容长度、路径、内容。两个符号要紧挨着，所以用汇编
asm(".section .rodata\n.globl gts7l_dsp_files_start, gts7l_dsp_files_end\ngts7l_dsp_files_start: .long 2, 4\n.ascii \"/a\\0\\0test\"\ngts7l_dsp_files_end: .byte 0\n.text");
static uint32_t interval[4];                        // 系统要求的间隔，微秒
static int delivered[4];
static bool stuck;                                  // HID 堵住了
extern "C" void gts7l_motion_sample(int kind, const uint32_t *, uint64_t) {
  while (__atomic_load_n(&stuck, __ATOMIC_ACQUIRE)) IOSleep(10);
  __atomic_fetch_add(&delivered[kind], 1, __ATOMIC_RELAXED);
}
extern "C" uint32_t gts7l_motion_interval(int kind) { return __atomic_load_n(&interval[kind], __ATOMIC_RELAXED); }

// 模仿的传感器进程，由 chip.m 保护
static const char *const names[] = {"accel", "gyro", "mag", "ambient_light"};
static struct Chip {
  std::mutex m;
  bool up = true, serving, offered;                 // serving：取请求的调用在它手里，说明文件服务可用
  int attached, served, refuse, unsent, stopEarly;  // refuse：再拒绝几次采样请求；unsent：再有几次发不出去；stopEarly：连接以后马上停掉几次
  int notYet;                                       // 再拒绝几次连接
  bool hidden[4];                                   // 还没有就绪，查找时说没有
  int searches[4], requests[4];                     // 查找过几次；要求过几次采样率
  bool full; int tried;                             // 收不下我们的消息；这期间试过几次
  uint32_t rate[4], serial = 1;
} chip;
static dsp::Link slpi;
static DspChannel channel;
static std::mutex sorting;                         // 相当于 DspLink.cpp 的 networkLock，看消息属于哪一种时持有，交的时候不持有
static struct { dsp::Link::Sort sort; dsp::Link::Receive receive; void *context; } listeners[8];

// 两个线程各自按顺序做事，相当于 control 和 events 两条队
struct Worker {
  std::mutex lock;
  std::condition_variable came;
  std::deque<std::function<void()>> work;
  void later(std::function<void()> f) { std::lock_guard<std::mutex> hold(lock); work.push_back(std::move(f)); came.notify_one(); }
  void run() {
    for (;;) {
      std::unique_lock<std::mutex> hold(lock);
      came.wait(hold, [this] { return !work.empty(); });
      auto f = std::move(work.front());
      work.pop_front();
      hold.unlock();
      f();
    }
  }
};
static Worker control, events;
static void later(std::function<void()> f) { control.later(std::move(f)); }
static void deliver(uint32_t port, std::vector<uint8_t> message) {
  std::lock_guard<std::mutex> hold(sorting);
  const auto &l = listeners[port & 7];
  if (!l.receive) return;
  struct qrtr_packet p = {};
  p.size = static_cast<uint32_t>(message.size());
  p.data = message.data();
  const uint64_t now = mach_absolute_time();
  const bool sample = l.sort(l.context, &p, now) != MESSAGE_CONTROL;
  (sample ? events : control).later([=] { struct qrtr_packet copy = p; copy.data = message.data(); l.receive(l.context, &copy, {now, 0}); });
}
static void answer(uint32_t port, uint32_t transaction, bool accepted) {
  std::vector<uint8_t> m(QMI_HEADER + 7);
  qmi_header(m.data(), QMI_RESPONSE, transaction, SENSOR_REQUEST, 7);
  const uint8_t result[] = {2, 4, 0, static_cast<uint8_t>(accepted ? 0 : 1), 0, static_cast<uint8_t>(accepted ? 0 : 3), 0};
  memcpy(m.data() + QMI_HEADER, result, sizeof result);
  deliver(port, m);
}
static void tell(uint32_t port, uint64_t low, uint64_t high, uint32_t message, const std::vector<uint8_t> &payload) {
  std::vector<uint8_t> body = {0x0a, 18, 0x09, 0, 0, 0, 0, 0, 0, 0, 0, 0x11, 0, 0, 0, 0, 0, 0, 0, 0,
                               0x12, static_cast<uint8_t>(16 + payload.size()), 0x0d, 0, 0, 0, 0, 0x11, 1, 0, 0, 0, 0, 0, 0, 0, 0x1a, static_cast<uint8_t>(payload.size())};
  dsp_put64(&body[3], low); dsp_put64(&body[12], high); dsp_put32(&body[23], message);
  body.insert(body.end(), payload.begin(), payload.end());
  const auto bytes = static_cast<uint32_t>(body.size());
  std::vector<uint8_t> m(QMI_HEADER + 5);
  qmi_header(m.data(), QMI_INDICATION, 0, SENSOR_REPORT_SMALL, 5 + bytes);
  m[QMI_HEADER] = 2; dsp_put16(&m[QMI_HEADER + 1], 2 + bytes); dsp_put16(&m[QMI_HEADER + 3], bytes);
  m.insert(m.end(), body.begin(), body.end());
  deliver(port, m);
}
static void stopProcess() {                         // 所有订阅和欠着的回答都没有了
  { std::lock_guard<std::mutex> hold(chip.m); chip.up = chip.serving = chip.offered = false; memset(chip.rate, 0, sizeof chip.rate); }
  later([] {
    __atomic_store_n(&slpi.processState, PROCESS_DOWN, __ATOMIC_RELEASE);
    if (slpi.processLost) slpi.processLost();
  });
}
static void startProcess() {
  { std::lock_guard<std::mutex> hold(chip.m); chip.up = true; chip.serial++; }
  later([] { __atomic_store_n(&slpi.processState, PROCESS_UP, __ATOMIC_RELEASE); });
}
static void sample() {                              // 每 5 毫秒（模拟时间）看哪些传感器到时间了
  for (uint64_t tick = 0;; tick++) {
    for (unsigned i = 0; i < 4; i++) {
      { std::lock_guard<std::mutex> hold(chip.m); if (!chip.rate[i] || tick % (200 / chip.rate[i])) continue; }
      tell(0x4001 + i, 1 + i, 0, SENSOR_SAMPLE, {0x0a, 12, 0, 0, 0x80, 0x3f, 0, 0, 0, 0, 0, 0, 0, 0, 0x10, 3});
    }
    IOSleep(5);
  }
}

bool dsp_send(DspChannel *, const void *data, size_t) {
  const auto *m = static_cast<const uint8_t *>(data);
  const uint64_t context = dsp_get64(m + 8), bus = dsp_get64(m + 24);
  const uint32_t handle = dsp_get32(m + 16), scalars = dsp_get32(m + 20), method = rpc_method(scalars);
  uint8_t *const window = IOBufferMemoryDescriptor::first->data;    // 驱动的共用内存
  std::lock_guard<std::mutex> hold(chip.m);
  if (!chip.up) return true;                        // 发出去了，没有人回答
  if (handle == RPC_LISTENER && method == 4) { chip.serving = true; chip.served++; return true; }
  if (handle == RPC_CONTROL && method == 0) {
    uint8_t *memory = window + (bus & 0xfffffff);
    dsp_put32(window + (dsp_get64(memory + 32) & 0xfffffff), 0x55);
  }
  bool refused = false;
  if (handle == RPC_PROCESS) {
    refused = chip.notYet && chip.notYet--;
    if (!refused) chip.attached++;
    if (chip.stopEarly && chip.stopEarly--) std::thread([] { IOSleep(1); stopProcess(); IOSleep(700); startProcess(); }).detach();
  }
  std::vector<uint8_t> reply(16);
  dsp_put64(reply.data(), context);
  dsp_put32(&reply[8], refused ? 5 : 0);
  later([=] { channel.receive(channel.context, reply.data(), reply.size()); });
  return true;
}
const char *process_state_name(uint32_t) { return "in some state"; }

namespace dsp {
void logSensorSupply(const char *) {}
DspChannel *Link::open(const char *, const struct glink_need *, unsigned, DspReceive receive, void *context, bool) { channel.receive = receive; channel.context = context; return &channel; }
unsigned Link::waitProcess(unsigned most) {
  for (unsigned i = 0; i < most; i += 10) { if (__atomic_load_n(&processState, __ATOMIC_ACQUIRE) == PROCESS_UP) return i; IOSleep(10); }
  return most;
}
bool Link::listen(uint32_t port, Sort sort, Receive receive, void *context) {
  std::lock_guard<std::mutex> hold(sorting);
  listeners[port & 7] = {sort, receive, context};
  return true;
}
bool Link::findService(uint32_t service, struct qrtr_service *found) {
  std::lock_guard<std::mutex> holdChip(chip.m);
  if (service != SENSOR_SERVICE || !chip.up || !chip.serving) return false;    // 读到配置以后才登记
  *found = {service, 1, 9, 1, chip.serial};
  return true;
}
bool Link::canSend(size_t) { std::lock_guard<std::mutex> hold(chip.m); return !chip.full; }
bool Link::sendTo(const struct qrtr_service &service, uint32_t port, const uint8_t *data, size_t bytes) {
  std::lock_guard<std::mutex> holdChip(chip.m);
  if (chip.full) { chip.tried++; return false; }
  if (!chip.up || service.serial != chip.serial) return true;
  struct qmi_message q;
  if (!qmi_read(data, bytes, &q)) abort();
  const uint32_t message = dsp_get32(data + 33);
  const unsigned which = static_cast<unsigned>(dsp_get64(data + 15)) - 1;
  if (message == SENSOR_FIND_REQUEST) {
    if (port - 0x4001 > 3) abort();
    chip.searches[port - 0x4001]++;
    answer(port, q.transaction, true);
    if (chip.hidden[port - 0x4001]) return true;
    const char *name = names[port - 0x4001];
    std::vector<uint8_t> found = {0x0a, static_cast<uint8_t>(strlen(name))};
    found.insert(found.end(), name, name + strlen(name));
    const uint8_t id[] = {0x12, 18, 0x09, static_cast<uint8_t>(port - 0x4000), 0, 0, 0, 0, 0, 0, 0, 0x11, 0, 0, 0, 0, 0, 0, 0, 0};
    found.insert(found.end(), id, id + sizeof id);
    tell(port, sensor_directory.low, sensor_directory.high, SENSOR_FOUND, found);
    return true;
  }
  if (which > 3) abort();
  if (message == SENSOR_STREAM || message == SENSOR_ON_CHANGE || message == SENSOR_DISABLE) {
    chip.requests[which]++;
    if (chip.unsent && chip.unsent--) return false;
    if (chip.refuse && chip.refuse--) { answer(port, q.transaction, false); return true; }
    chip.rate[which] = message == SENSOR_STREAM ? 50 : message == SENSOR_ON_CHANGE ? 5 : 0;
  }
  answer(port, q.transaction, true);
  return true;
}
static std::mutex awakeLock;
static std::condition_variable awakeCame;
void pauseThread(int *, unsigned milliseconds) { std::unique_lock<std::mutex> hold(awakeLock); awakeCame.wait_for(hold, std::chrono::microseconds(milliseconds * 1000ull / speed)); }
void wakeThread(int *) { awakeCame.notify_all(); }
bool startThread(thread_continue_t body, void *context) { std::thread([=] { body(context, 0); }).detach(); return true; }
}  // namespace dsp

static int count(const int *value) { return __atomic_load_n(value, __ATOMIC_RELAXED); }
template <class F> static bool within(unsigned seconds, F condition) {             // 模拟的秒数
  for (unsigned i = 0; i < seconds * 20; i++) { if (condition()) return true; IOSleep(50); }
  return condition();
}
static bool flows(int kind, unsigned seconds) { const int before = count(&delivered[kind]); return within(seconds, [=] { return count(&delivered[kind]) > before + 20; }); }
static bool quiet(int kind) { const int before = count(&delivered[kind]); IOSleep(3000); return count(&delivered[kind]) == before; }
static void want(int kind, uint32_t microseconds) { __atomic_store_n(&interval[kind], microseconds, __ATOMIC_RELAXED); }

static int searches(int kind) { std::lock_guard<std::mutex> hold(chip.m); return chip.searches[kind]; }
static void start() { CHECK(dsp::startFileServer(&slpi) && dsp::startSensors(&slpi)); }

static void rates() {
  want(0, 20000);
  start();
  CHECK(flows(0, 30));
  // 没有程序需要时真的停下
  want(0, 0);
  IOSleep(4000);
  CHECK(quiet(0) && !chip.rate[0]);
  // 发不出去、被拒绝以后会再请求
  { std::lock_guard<std::mutex> hold(chip.m); chip.unsent = 2; chip.refuse = 2; }
  want(0, 20000);
  CHECK(flows(0, 60));
  // 停止的请求被拒绝，也会再请求
  { std::lock_guard<std::mutex> hold(chip.m); chip.refuse = 2; }
  want(0, 0);
  CHECK(within(60, [] { std::lock_guard<std::mutex> hold(chip.m); return !chip.rate[0]; }) && quiet(0));
}
// 进程重新启动：重新连接文件服务，查找传感器，恢复系统要求的订阅，不要的不恢复
static void restarts() {
  want(1, 20000); want(3, 200000);
  start();
  CHECK(flows(1, 30) && flows(3, 60));
  for (int round = 0; round < 4; round++) {
    const int attached = chip.attached;
    stopProcess();
    IOSleep(static_cast<unsigned>(300 + 700 * round));
    CHECK(quiet(1));
    startProcess();
    CHECK(flows(1, 60) && flows(3, 120) && quiet(0) && chip.attached == attached + 1);
  }
}
static void unsteady() {                            // 连接到一半又停掉，几次以后才稳定
  want(1, 20000);
  start();
  CHECK(flows(1, 30));
  { std::lock_guard<std::mutex> hold(chip.m); chip.stopEarly = 4; }
  stopProcess();
  IOSleep(500);
  startProcess();
  CHECK(flows(1, 300) && !chip.stopEarly);
}
static void late() {                                // 一个传感器一分多钟以后才就绪，服务一直都在：照样找得到，也不频繁去问
  chip.hidden[1] = true;
  want(0, 20000); want(1, 20000);
  start();
  CHECK(flows(0, 30));
  IOSleep(85000);
  CHECK(quiet(1) && searches(1) >= 12 && searches(1) <= 14);
  { std::lock_guard<std::mutex> hold(chip.m); chip.hidden[1] = false; }
  CHECK(flows(1, 90) && searches(1) <= 15 && searches(0) < 3);
}
static void refused() {                             // 第一次连接一直被拒绝，后来进程就绪了：不用重启
  chip.notYet = 230;
  want(0, 20000);
  start();
  CHECK(flows(0, 90) && chip.attached == 1);
}

static void blocked() {                             // HID 堵住：别的传感器照样能开始，正在采样的不会被当成没有读数而反复请求
  want(0, 20000);
  start();
  CHECK(flows(0, 30));
  __atomic_store_n(&stuck, true, __ATOMIC_RELEASE);
  want(1, 20000);
  CHECK(within(20, [] { std::lock_guard<std::mutex> hold(chip.m); return chip.rate[1] != 0; }));
  IOSleep(15000);
  { std::lock_guard<std::mutex> hold(chip.m); CHECK(chip.requests[0] == 1 && chip.requests[1] == 1); }
  __atomic_store_n(&stuck, false, __ATOMIC_RELEASE);
  CHECK(flows(0, 10) && flows(1, 10));
}

static void unsendable() {                          // 发送一直堵着：越来越少试；通了以后几秒之内就有读数
  chip.full = true;
  want(0, 20000); want(1, 20000);
  start();
  IOSleep(150000);
  { std::lock_guard<std::mutex> hold(chip.m); CHECK(chip.tried >= 8 && chip.tried <= 24); chip.full = false; }     // 四个传感器一共
  CHECK(within(8, [] { std::lock_guard<std::mutex> hold(chip.m); return chip.rate[0] && chip.rate[1]; }) && flows(0, 5) && flows(1, 5));
}

int main(int argc, char **argv) {
  static void (*const cases[])() = {rates, restarts, unsteady, late, refused, blocked, unsendable};
  const int which = argc > 1 ? atoi(argv[1]) : 0;
  slpi.processState = PROCESS_UP;
  std::thread([] { control.run(); }).detach();
  std::thread([] { events.run(); }).detach();
  std::thread(sample).detach();
  cases[which]();
  printf("sensors %d: %d checks passed\n", which, checks);
  fflush(stdout);
  _Exit(0);
}
