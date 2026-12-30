// 内核里的相机服务、镜头和接收端：真的线程，模仿的硬件。检查启动失败、停不下来、画面没有归还、SMMU 的内容丢失这些平时碰不到的情况
#include "fakes/hardware.h"
#include "Gts7lCamera/CameraService.h"
#include "Gts7lCamera/Sensor.h"
#include "Gts7lCamera/Cci.h"
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; printf("FAILED line %d: %s\n", __LINE__, #c); } } while (0)

// ---- 模仿的硬件 ----
Hardware hardware;
std::atomic<int> fail_after{0}, locks{0}, objects{0}, memories{0};
IOService *IOService::registered;
extern "C" uint64_t mach_absolute_time(void) { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return static_cast<uint64_t>(t.tv_sec) * NSEC_PER_SEC + static_cast<uint64_t>(t.tv_nsec); }
extern "C" void fake_log(const char *line) { if (getenv("SHOW")) fputs(line, stdout); }
extern "C" unsigned fake_argument(const char *) { return 0; }
extern "C" void proc_selfname(char *name, int size) { snprintf(name, static_cast<size_t>(size), "test"); }
static thread_continue_t late_body;
extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t body, void *context, integer_t, thread_t *thread) {
  if (!hardware.late_thread) return kernel_thread_start(body, context, thread);
  late_body = body;
  return kernel_thread_start([](void *c, wait_result_t w) { usleep(100000); late_body(c, w); }, context, thread);
}

constexpr uint64_t lite = 0xacd9000;
constexpr uint32_t period = 33333333, resetDone = 1u << 17, frameDone = 1u << 4;
uint32_t Registers::read(unsigned offset) const {
  std::lock_guard<std::recursive_mutex> hold(hardware.mutex);
  if (base + offset == lite + 0x1a28 && hardware.writing && hardware.queued && !hardware.stalled && mach_absolute_time() - hardware.frame >= period) {
    hardware.frame = mach_absolute_time();
    hardware.address[0] = hardware.address[1];
    hardware.queued--;
    hardware.registers[lite + 0x1a28] |= frameDone;
  }
  return hardware.registers[base + offset];
}
void Registers::write(unsigned offset, uint32_t value) const {
  std::lock_guard<std::recursive_mutex> hold(hardware.mutex);
  auto &r = hardware.registers;
  switch (base + offset) {
  case lite + 0x0c: if (hardware.reset_fails) return; r[lite + 0x40] |= resetDone; hardware.writing = false; hardware.queued = 0; hardware.step("reset"); return;
  case lite + 0x34: r[lite + 0x40] &= ~value; return;
  case lite + 0x1a20: r[lite + 0x1a28] &= ~value; return;
  case lite + 0x210: r[lite + 0x270] |= 1; return;
  case lite + 0x1c00: if (value & 1) { hardware.writing = true; hardware.frame = mach_absolute_time(); hardware.step("writer on"); } return;
  case lite + 0x1c04: if (hardware.queued < 2) hardware.address[hardware.queued++] = value; return;
  }
  r[base + offset] = value;
}

bool power_open() { hardware.step("power on"); return hardware.powered = !hardware.open_fails; }
bool power_close() {
  hardware.step("power off");
  if (hardware.off_fails) return false;
  std::lock_guard<std::recursive_mutex> hold(hardware.mutex);
  hardware.powered = hardware.writing = false;
  return true;
}
bool power_memory_ready() { return hardware.powered && !hardware.no_path; }
void power_look() {}
bool receiver_clocks(unsigned, bool) { return hardware.powered; }
bool sensor_supply(const sensor &, bool on) { hardware.step(on ? "sensor on" : "sensor off"); if (on && hardware.supplied) hardware.supplied(); return true; }
bool cci_open() { hardware.step("bus on"); return !hardware.bus_fails; }
void cci_close() { hardware.step("bus off"); }
static std::atomic<uint32_t> frameLines;
bool sensor_read(const sensor &s, uint16_t, unsigned, uint16_t *value) { *value = s.id; return true; }
bool sensor_write_register(const sensor &, uint16_t address, uint16_t value, unsigned) { if (address == SENSOR_FRAME_LINES) frameLines = value; return true; }
bool sensor_write_table(const sensor &s, const sensor_write *table, unsigned) { if (table == s.start) hardware.step("stream on"); if (table == s.stop) hardware.step("stream off"); return true; }
static const sensor_write on[] = {{0x100, 1, 1, 0}}, off[] = {{0x100, 0, 1, 0}};
static sensor one(uint8_t position) {
  sensor s = {};
  s.name = "test"; s.id = 0x1234; s.lanes = 4; s.margin = 6; s.position = position; s.width = 64; s.height = 48; s.frame_lines_30 = 1000; s.line_ns = 33333; s.gain_max = 512;
  s.start = on; s.stop = off; s.start_count = s.stop_count = 1;
  return s;
}
extern const sensor camera_sensors[] = {one(CAMERA_BACK), one(CAMERA_FRONT)};
extern const unsigned camera_sensor_count = 2;

// ---- 使用者 ----
struct Client {
  IOUserClient *port = nullptr;
  Client() { CHECK(!IOService::registered->newUserClient(nullptr, nullptr, 0, nullptr, &port)); }
  int call(uint32_t what, std::initializer_list<uint64_t> in, uint64_t *out = nullptr, camera_frame *frame = nullptr) {
    IOExternalMethodArguments a = {};
    a.scalarInput = in.begin(); a.scalarInputCount = static_cast<uint32_t>(in.size());
    a.scalarOutput = out; a.scalarOutputCount = out != nullptr;
    a.structureOutput = frame; a.structureOutputSize = frame ? sizeof *frame : 0;
    return port->externalMethod(what, &a, nullptr, nullptr, nullptr);
  }
  uint64_t start(uint32_t stream = 0, int expected = 0) { uint64_t n = 0; const int got = call(CAMERA_START, {stream}, &n); if (got != expected) printf("start: %x\n", got); CHECK(got == expected); return n; }
  camera_frame wait(uint64_t n) { camera_frame f = {}; CHECK(!call(CAMERA_WAIT, {n}, nullptr, &f)); return f; }
};
static void clear() { std::lock_guard<std::recursive_mutex> hold(hardware.mutex); hardware.steps.clear(); }
static uint64_t ms() { return mach_absolute_time() / NSEC_PER_MSEC; }

// 公布到一半失败：什么也不能留下，之后还能再来
static void publishing() {
  IOService::getResourceService();
  const int before = objects, lockBefore = locks;
  int tries = 0;
  for (bool done = false; !done && tries < 10; tries++) {
    fail_after = tries + 1;
    done = camera_publish(&sensorCamera);
    CHECK(done || (!IOService::registered && objects == before && locks == lockBefore));
  }
  fail_after = 0;
  CHECK(tries > 4 && IOService::registered);               // 锁、服务对象、初始化、挂接、启动各失败过一次
}

// 分配到一半失败：已经分到的要还回去
static void allocating(Client &a) {
  const int before = memories;
  for (int n = 1; n <= CAMERA_BUFFERS; n++) { fail_after = n; a.start(0, kIOReturnNoMemory); CHECK(memories == before); }
  fail_after = 0;
}

// 正在读的画面：停止之后也不收回，下一次采集要等它归还
static void lending(Client &a, Client &b) {
  const uint64_t n = a.start();
  const camera_frame f = a.wait(n);
  a.call(CAMERA_STOP, {n});
  uint64_t begun = ms();
  clear();
  b.start(0, kIOReturnBusy);
  CHECK(ms() - begun >= 900 && ms() - begun < 3000 && !hardware.count("power on"));     // 等到放弃，没有碰过硬件
  std::atomic<bool> returned{false};
  pthread_t thread;
  struct Both { Client *a; uint64_t n; std::atomic<bool> *returned; } both = {&a, n, &returned};
  pthread_create(&thread, nullptr, [](void *p) -> void * {
    auto *x = static_cast<Both *>(p);
    usleep(200000);
    x->returned->store(true);
    x->a->call(CAMERA_DONE, {x->n});
    return nullptr;
  }, &both);
  const uint64_t m = b.start();
  CHECK(returned && m != n);
  pthread_join(thread, nullptr);
  // 采集期间也不会把借出去的再排进队列
  const camera_frame g = b.wait(m);
  for (int i = 0; i < 100; i++) {
    std::lock_guard<std::recursive_mutex> hold(hardware.mutex);
    for (int q = 0; q < hardware.queued; q++) CHECK(hardware.address[q] != 0x10000000 + g.buffer * 0x2000000);
    usleep(2000);
  }
  a.call(CAMERA_DONE, {m});                                // 别人的编号不算
  b.call(CAMERA_STOP, {m});
  CHECK(f.sequence && g.sequence);
  // 连接关闭也算归还
  Client c;
  begun = ms();
  b.port->clientClose();
  const uint64_t k = c.start();
  CHECK(ms() - begun < 900);
  c.call(CAMERA_STOP, {k});
  c.port->clientClose();
}

static void failing(Client &a) {
  // 供电没有打开：后面的都没有做过，撤销时也不能碰
  hardware.open_fails = true;
  clear();
  a.start(0, kIOReturnIOError);
  CHECK(!hardware.count("stream off") && !hardware.count("sensor off") && !hardware.count("reset") && !hardware.count("bus off") && !hardware.count("power off"));
  hardware.open_fails = false;

  // 复位和断电都得不到确认：硬件可能还在写，下一次打开不能清空缓冲区，直到复位得到确认
  uint64_t n = a.start();
  a.wait(n);
  IOOptionBits options;
  IOMemoryDescriptor *shared = nullptr;
  CHECK(!a.port->clientMemoryForType(0, &options, &shared));
  hardware.reset_fails = hardware.off_fails = true;
  a.call(CAMERA_STOP, {n});
  a.call(CAMERA_DONE, {n});
  auto *bytes = static_cast<uint8_t *>(static_cast<IOBufferMemoryDescriptor *>(shared)->getBytesNoCopy());
  bytes[100] = 0x5a;
  a.start(0, kIOReturnIOError);
  CHECK(hardware.writing && bytes[100] == 0x5a);
  // 还在写的时候，它用的登记和映射表也不能动，哪怕已经缺了
  uint32_t match[16];
  memcpy(match, hardware.match, sizeof match);
  memset(hardware.match, 0, sizeof hardware.match);
  hardware.bank = false;
  const int programmed = hardware.programmed, placed = hardware.placed;
  a.start(0, kIOReturnIOError);                            // 再试也一样，不能因为试过一次就当成停好了
  CHECK(hardware.writing && bytes[100] == 0x5a && hardware.programmed == programmed && hardware.placed == placed);
  memcpy(hardware.match, match, sizeof match);
  hardware.bank = true;
  hardware.reset_fails = false;
  n = a.start();
  CHECK(bytes[100] != 0x5a);
  a.call(CAMERA_STOP, {n});
  // 复位没有确认，但断过电：可以直接重新开始
  hardware.off_fails = false;
  n = a.start();
  hardware.reset_fails = true;
  a.call(CAMERA_STOP, {n});
  CHECK(!hardware.writing);
  hardware.reset_fails = false;
  a.call(CAMERA_STOP, {a.start()});

  // 每一步失败时，只撤销做过的。传感器和接收端都还没有碰过，缓冲区也没有清空
  bytes[100] = 0x5a;
  bool *const switches[] = {&hardware.bus_fails, &hardware.no_path, nullptr};
  for (bool *fails : switches) {
    if (fails) *fails = true; else hardware.bank = false;  // 最后一种：确认停下之后，映射表不能用
    clear();
    a.start(0, kIOReturnIOError);
    CHECK((hardware.steps == std::vector<std::string>{"power on", "bus on", "bus off", "power off"}));
    CHECK(bytes[100] == 0x5a && !hardware.powered);
    if (fails) *fails = false; else hardware.bank = true;
  }
  a.call(CAMERA_STOP, {a.start()});
  CHECK(bytes[100] != 0x5a);
  shared->release();
}

// SMMU 里的登记和映射表不能只信自己记得的
static void remapping(Client &a) {
  CHECK(hardware.programmed == 1 && hardware.placed == 4);
  for (unsigned i = 0; i < 16; i++) if (hardware.match[i]) { hardware.match[i] = 0; break; }              // 丢了一项
  a.call(CAMERA_STOP, {a.start()});
  CHECK(hardware.programmed == 1 && hardware.placed == 5);
  a.call(CAMERA_STOP, {a.start()});
  CHECK(hardware.placed == 5);                             // 都在时什么也不写
  hardware.bank = false;                                   // 映射表没了，登记还指着它：不能开始，也不能另选一张
  a.start(0, kIOReturnIOError);
  CHECK(hardware.programmed == 1 && !hardware.writing);
  memset(hardware.match, 0, sizeof hardware.match);        // 整个 SMMU 都重新开始过
  a.call(CAMERA_STOP, {a.start()});
  CHECK(hardware.programmed == 2 && hardware.placed == 9 && hardware.bank);
}

// 登记是不是正好齐全：四个编号各有一项匹配，都指向我们的表
static bool registered() {
  std::map<uint32_t, int> matches, targets;
  for (unsigned i = 0; i < 16; i++) if (hardware.match[i]) { matches[hardware.match[i]]++; targets[hardware.target[i]]++; }
  return matches.size() == 4 && targets.size() == 1 && targets.begin()->second == 4;
}
// 连续打开八次，每次之前都先出一种问题
static void reopening(Client &a) {
  unsigned mine[4], n = 0;
  for (unsigned i = 0; i < 16; i++) if (hardware.match[i] && n < 4) mine[n++] = i;
  CHECK(n == 4 && registered());
  // 只丢登记，任意几项：每次都补上
  for (unsigned lost = 0; lost < 16; lost++)
    for (int i = 0; i < 8; i++) {
      const int before = hardware.placed;
      n = 0;
      for (unsigned e = 0; e < 16; e++) if (hardware.match[e]) { if (lost & 1u << n) hardware.match[e] = 0; n++; }
      a.call(CAMERA_STOP, {a.start()});
      CHECK(registered() && hardware.placed == before + __builtin_popcount(lost));
    }
  // 映射表和登记每次都全部丢失：成功的不占次数
  const int programmed = hardware.programmed;
  for (int i = 0; i < 8; i++) {
    hardware.bank = false;
    memset(hardware.match, 0, sizeof hardware.match);
    a.call(CAMERA_STOP, {a.start()});
    CHECK(registered() && hardware.bank);
  }
  CHECK(hardware.programmed == programmed + 8);
  // 映射表一时对不上，登记还在：不能开始，恢复之后接着用
  const int placed = hardware.placed;
  for (int i = 0; i < 8; i++) {
    hardware.bank = false;
    a.start(0, kIOReturnIOError);
    hardware.bank = true;
    a.call(CAMERA_STOP, {a.start()});
  }
  CHECK(hardware.programmed == programmed + 8 && hardware.placed == placed);
  // 有一项一时指向别处：不能开始，不能覆盖；恢复之后又能用，不会当成别人的
  n = 0;
  for (unsigned i = 0; i < 16; i++) if (hardware.match[i] && n < 4) mine[n++] = i;
  for (unsigned which = 0; which < 4; which++)
    for (int i = 0; i < 8; i++) {
      const uint32_t before = hardware.target[mine[which]];
      hardware.target[mine[which]] = before + 1;
      clear();
      a.start(0, kIOReturnIOError);
      a.start(0, kIOReturnIOError);
      CHECK(hardware.target[mine[which]] == before + 1 && !hardware.writing && !hardware.count("writer on"));
      hardware.target[mine[which]] = before;
      a.call(CAMERA_STOP, {a.start()});
      CHECK(registered() && hardware.placed == placed);
    }
  // 一项指向别处时，另一项丢了：都要等前一项恢复。丢的那项自己又回来时接着用，不再加一项
  for (int i = 0; i < 8; i++) {
    const uint32_t target = hardware.target[mine[0]], match = hardware.match[mine[1]];
    hardware.target[mine[0]] = target + 1;
    hardware.match[mine[1]] = 0;
    a.start(0, kIOReturnIOError);
    CHECK(!hardware.match[mine[1]]);
    hardware.target[mine[0]] = target;
    hardware.match[mine[1]] = match;
    a.call(CAMERA_STOP, {a.start()});
    CHECK(registered() && hardware.placed == placed);
  }
}

// 只有核对过整张表才能开始写内存：每个需要的编号正好匹配一项，那一项用的是我们的表
static void doubting(Client &a) {
  auto refused = [&a] {
    const int placed = hardware.placed, tried = hardware.refused;
    uint32_t match[16], target[16];
    memcpy(match, hardware.match, sizeof match); memcpy(target, hardware.target, sizeof target);
    clear();
    a.start(0, kIOReturnIOError);
    CHECK(!hardware.writing && !hardware.count("writer on"));
    // 弄不清时保留现场，一项也不写
    CHECK(hardware.placed == placed && hardware.refused == tried && !memcmp(match, hardware.match, sizeof match) && !memcmp(target, hardware.target, sizeof target));
  };
  const unsigned bank = hardware.target[15] & 0xff;
  CHECK(registered() && !hardware.match[0]);
  // 相机关着的时候多了一项：匹配其中一个编号或者两个，指向别处或者我们的表，都不能开始。它不见了就能用
  for (uint32_t extra : {gpu_smr(0x800, 0), gpu_smr(0xc00, 0), gpu_smr(0x840, 0x400), gpu_smr(0, 0x7fff)})
    for (uint32_t target : {0u, bank, 1u << 16}) {
      hardware.match[0] = extra; hardware.target[0] = target;
      refused();
      refused();
      hardware.match[0] = hardware.target[0] = 0;
      a.call(CAMERA_STOP, {a.start()});
      CHECK(registered());
    }
  // 多出来的一项与相机无关
  hardware.match[0] = gpu_smr(0x1000, 0x400);
  a.call(CAMERA_STOP, {a.start()});
  hardware.match[0] = 0;
  // 别人占着需要的编号时，其余的也不登记
  uint32_t match[16];
  memcpy(match, hardware.match, sizeof match);
  memset(hardware.match, 0, sizeof hardware.match);
  hardware.match[0] = gpu_smr(0xc00, 0);
  refused();
  hardware.match[0] = 0;
  // 被拒绝，但恢复了原样：换一项再试
  hardware.refuse = 1;
  int tried = hardware.refused;
  a.call(CAMERA_STOP, {a.start()});
  CHECK(registered() && hardware.refused == tried + 1);
  // 被拒绝，编号却留在了表里：这一次到此为止，不写别的项。以后每次也不能开始，直到它不见
  for (int nth = 0; nth < 2; nth++) {
    memset(hardware.match, 0, sizeof hardware.match);
    hardware.residue = true;
    hardware.refuse = 1;
    tried = hardware.refused;
    const int placed = hardware.placed;
    memset(hardware.target, 0, sizeof hardware.target);
    a.start(0, kIOReturnIOError);
    CHECK(!hardware.writing && hardware.refused == tried + 1 && hardware.placed == placed);
    hardware.residue = false;
    refused();
    refused();
    memset(hardware.match, 0, sizeof hardware.match);
    a.call(CAMERA_STOP, {a.start()});
    CHECK(registered());
  }
}

// 登记表核对过之后、开始写之前又变了，或者断流以后重新开始时已经变了：每次允许写之前都再看一遍
static void changing(Client &a) {
  static const uint32_t other = gpu_smr(0xc00, 0);
  void (*const changes[])() = {[] { hardware.match[0] = other; }, [] { hardware.target[15] ^= 1; }, [] { hardware.bank = false; }, [] { hardware.returning = 1u << 1; }};
  auto restore = [] { std::lock_guard<std::recursive_mutex> hold(hardware.mutex); hardware.match[0] = 0; hardware.target[15] = hardware.target[14]; hardware.bank = true; hardware.returning = 0; };
  CHECK(registered() && !hardware.match[0] && hardware.match[15] && hardware.target[15] == hardware.target[14]);
  hardware.fault = 1u << 10 | 1u << 31;                    // 以前的错误会清掉；第 10 位是格式，不是错误，平板上一直有
  for (auto change : changes) {
    hardware.supplied = change;
    clear();
    a.start(0, kIOReturnIOError);
    CHECK(!hardware.writing && !hardware.count("writer on") && hardware.count("sensor on") == 1 && !hardware.powered);
    hardware.supplied = nullptr;
    restore();
    a.call(CAMERA_STOP, {a.start()});
  }
  for (auto change : changes) {
    const uint64_t n = a.start();
    CHECK(a.wait(n).sequence);
    { std::lock_guard<std::recursive_mutex> hold(hardware.mutex); hardware.stalled = true; change(); hardware.steps.clear(); }
    for (const uint64_t until = ms() + 5000; hardware.count("reset") < 3 && ms() < until;) usleep(2000);
    CHECK(hardware.count("reset") >= 3 && !hardware.count("writer on"));                                  // 试过重新开始，但没有打开
    { std::lock_guard<std::recursive_mutex> hold(hardware.mutex); hardware.stalled = false; }
    restore();
    camera_frame f = {};
    for (const uint64_t until = ms() + 5000; !f.sequence && ms() < until;) if (a.call(CAMERA_WAIT, {n}, nullptr, &f)) f = {};
    CHECK(f.sequence && hardware.count("writer on") == 1);
    a.call(CAMERA_STOP, {n});
    a.call(CAMERA_DONE, {n});
  }
}

// 启用映射表失败可能占掉一张，所以三次之后不再试。放在最后：这之后相机打不开了
static void exhausting(Client &a) {
  const int programmed = hardware.programmed;
  hardware.program_fails = true;
  for (int i = 0; i < 5; i++) {
    if (i == 2) {                                          // 中间成功过一次也不重新计数
      hardware.program_fails = false;
      a.call(CAMERA_STOP, {a.start()});
      hardware.program_fails = true;
    }
    hardware.bank = false;
    memset(hardware.match, 0, sizeof hardware.match);
    a.start(0, kIOReturnIOError);
  }
  CHECK(hardware.programmed == programmed + 4);
  hardware.program_fails = false;
  a.start(0, kIOReturnIOError);
  CHECK(hardware.programmed == programmed + 4 && !hardware.writing);
}

// 接收画面的线程还没有轮到，就已经设过曝光。它要知道传感器里现在是什么：以为已经写过的话，这次设置就丢了，照片信息里也是错的
static void early(Client &a) {
  hardware.late_thread = true;
  const uint64_t n = a.start();
  hardware.late_thread = false;
  CHECK(!a.call(CAMERA_EXPOSURE, {n, 900, 77, 15000}));
  camera_frame f = a.wait(n);
  CHECK(f.exposure == 250 && f.gain == 64 && f.least_ns == 1000 * 33333);                                 // 第一张还是启动时的设置
  for (int i = 0; i < 6 && f.exposure != 900; i++) f = a.wait(n);
  CHECK(f.exposure == 900 && f.gain == 77 && frameLines == 2000);
  a.call(CAMERA_STOP, {n});
  a.call(CAMERA_DONE, {n});
}

static void rates(Client &a) {
  const uint64_t n = a.start();
  const struct { uint32_t rate, lines, expected; } cases[] = {{24000, 200, 1250}, {25000, 200, 1200}, {29970, 200, 1001}, {15000, 200, 2000}, {30000, 200, 1000}, {30000, 1500, 1506}};
  uint32_t previous = 1000;
  for (const auto &c : cases) {
    CHECK(!a.call(CAMERA_EXPOSURE, {n, c.lines, 64, c.rate}));
    camera_frame f = {};
    for (int i = 0; i < 4; i++) {                          // 新的帧期从第几帧起生效没有把握，所以给出一个范围，两头只能是旧的和新的
      f = a.wait(n);
      for (uint32_t ns : {f.least_ns, f.most_ns}) CHECK(ns == c.expected * 33333 || ns == previous * 33333);
      CHECK(f.least_ns <= f.most_ns);
    }
    for (int i = 0; i < 4 && f.least_ns != f.most_ns; i++) f = a.wait(n);
    CHECK(f.least_ns == c.expected * 33333 && f.most_ns == c.expected * 33333);
    previous = c.expected;
    if (frameLines != c.expected) printf("rate %u: %u lines\n", c.rate, frameLines.load());
    CHECK(frameLines == c.expected);
  }
  CHECK(a.call(CAMERA_EXPOSURE, {n, 200, 64, 14999}) == kIOReturnBadArgument && a.call(CAMERA_EXPOSURE, {n, 200, 64, 30001}) == kIOReturnBadArgument);
  a.call(CAMERA_STOP, {n});
  a.call(CAMERA_DONE, {n});
}

// 文件检查的结果可能在公布之前就有了，公布时不能丢
static void parts(Client &a) {
  camera_info info = {};
  IOExternalMethodArguments arguments = {};
  arguments.structureOutput = &info; arguments.structureOutputSize = sizeof info;
  CHECK(!a.port->externalMethod(CAMERA_INFO, &arguments, nullptr, nullptr, nullptr));
  CHECK(info.abi == CAMERA_ABI && info.streams == 2 && info.parts == (CAMERA_PART_FORMATS | CAMERA_PART_JPEG));
  // 格式表开机时读不出来：每问一次再读一次，读出来的那一次就得到新的答案，之后不再读
  static int looks;
  looks = 0;
  camera_set_parts(CAMERA_PART_JPEG, [] {
    struct Again { static void look() { const bool ours = ++looks == 3; camera_set_parts(CAMERA_PART_JPEG | (ours ? CAMERA_PART_FORMATS : 0), ours ? nullptr : look); } };
    Again::look();
  });
  for (int i = 1; i <= 5; i++) {
    CHECK(!a.port->externalMethod(CAMERA_INFO, &arguments, nullptr, nullptr, nullptr));
    CHECK(looks == min(i, 3) && info.parts == (CAMERA_PART_JPEG | (i < 3 ? 0u : static_cast<uint32_t>(CAMERA_PART_FORMATS))));
  }
}

// 开机时的逐级检查，那时没有人打开过相机。它用自己的一组缓冲区，之后别的就用不了，所以放在另一个进程里
static void checking() {
  const pid_t child = fork();
  if (!child) {
    sensor_camera_check(5);
    _exit(hardware.count("writer on") == 5 && !hardware.writing && !hardware.powered ? 0 : 1);
  }
  int status = -1;
  CHECK(waitpid(child, &status, 0) == child && !status);
}

int main() {
  checking();
  camera_set_parts(CAMERA_PART_FORMATS | CAMERA_PART_JPEG, nullptr);
  publishing();
  Client a, b;
  parts(a);
  allocating(a);
  lending(a, b);
  failing(a);
  remapping(a);
  reopening(a);
  doubting(a);
  changing(a);
  early(a);
  rates(a);
  exhausting(a);
  puts(failures ? "FAILED" : "all checks passed");
  return failures != 0;
}
