// 整个 Microphone.cpp 在模拟的内核和 ADSP 上运行：开始、停止、ADSP 不出声、命令发不出去、回答丢失、迟到的旧声音
#include "../AudioRing.h"
#include "../Microphone.h"
#include "../MicLink.h"
#include "../TxMacro.h"
#include "adsp.h"
#include "fake_kernel.h"
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

World world;
thread_continue_t started;
void *const kernel_task = nullptr;
static glink theGlink;
static dsp::Link theLink = {new IOLock(), &theGlink};
DspChannel theChannel = {&theLink, 0, nullptr};
static const char *running = "";
void failed(int line, const char *what) {
  printf("%s：第 %d 行不成立：%s\n", running, line, what);
  for (size_t i = world.log.size() > 12 ? world.log.size() - 12 : 0; i < world.log.size(); i++) printf("    %s", world.log[i].c_str());
  fflush(stdout);
  _exit(1);
}

// ---- 平板 ----

enum : uint32_t { READ = 0x10DAC, OPEN = 0x10DB4, VERSIONS = 0x12905 };
static struct adsp chip;
static uint32_t recording;                       // 第几次录音，写在声音里。系统停止或者 ADSP 开始时都算新的一次
static bool mute, unanswered, quiet;             // ADSP 不再写声音；不回答 lost 指的命令；周围完全安静，样本都是 0
static uint32_t bytesFilled = PERIOD;            // 通知里说写了多少字节
static uint32_t lost, readsLost;                 // readsLost：前几条读取命令发不出去
static uint64_t late, again;                     // 声音写满以后，通知晚多久才到；again 不是 0 时，隔这么久再通知一次
static struct { uint64_t frames, old, last, gap; } heard;   // gap：两次之间最长隔了多久

static void deliver(const uint8_t *data, uint32_t size, uint64_t delay) {
  std::vector<uint8_t> copy(data, data + size);
  world.at(world.now + delay, [copy] { theChannel.receive(nullptr, copy.data(), copy.size()); });
}
static void fill() {
  if (!chip.running) return;
  if (!mute && chip.filled < chip.queued) {
    uint8_t out[APR_MAX_MESSAGE];
    auto *samples = reinterpret_cast<int16_t *>(world.window + (chip.queue[chip.filled % 16] & 0xF) * PERIOD);
    for (unsigned i = 0; i < PERIOD / 2; i++) samples[i] = quiet ? 0 : static_cast<int16_t>(recording * (i & 2 ? 10 : -10));
    const uint32_t size = dsp_fill(&chip, out);
    w32(out + 36, bytesFilled);
    deliver(out, size, 100 + late);
    if (again) deliver(out, size, 100 + late + again);
  }
  world.at(world.now + 10000, fill);
}
static bool toAdsp(const uint8_t *data, uint32_t size) {
  uint8_t out[APR_MAX_MESSAGE];
  const uint32_t opcode = u32(data + 16);
  if (opcode == READ && readsLost) { readsLost--; return false; }
  const bool was = chip.running;
  uint32_t answer;
  if (data[8] != 3 && opcode == VERSIONS) answer = dsp_reply(data, out, 0x110E8, (const uint32_t[2]){opcode, 3}, 2);      // 有这项服务，不认识这条命令
  else if (data[8] == 4 && opcode == 0x100E6 && !chip.started) answer = dsp_reply(data, out, 0x110E8, (const uint32_t[2]){opcode, 9}, 2);
  else answer = dsp_receive(&chip, data, size, out);
  // 把旧的一段当成新的，就会把同一段交出去两次，ADSP 会同时往里写
  CHECK(chip.queued - chip.filled <= PERIODS);
  if (chip.running && !was) { recording++; world.at(world.now + 10000, fill); }
  if (answer && opcode == lost && unanswered) { unanswered = false; return true; }
  if (answer) deliver(out, answer, 200);
  return true;
}
static void sink(void *, const int16_t *samples, uint32_t frames) {
  heard.frames += frames;
  if (heard.last) heard.gap = std::max(heard.gap, world.now - heard.last);
  heard.last = world.now;
  const int size = samples[0] < 0 ? -samples[0] : samples[0];
  if (static_cast<uint32_t>(size) != (quiet ? 0 : recording * 10) || !chip.running) heard.old += frames;
}
static bool clean() { return !chip.votes[0] && !chip.votes[1] && !chip.clocks[0] && !chip.started && !chip.mapped && !chip.open && !chip.device && !chip.running; }

static void prepare() {
  world.send = toAdsp;
  CHECK(mic_prepare(8, sink, nullptr) && started);
}
constexpr uint64_t second = 1000000;
static void listen(uint64_t from, uint64_t to) {
  world.at(world.now + from, [] { mic_listen(true); });
  if (to) world.at(world.now + to, [] { mic_listen(false); });
}
static void run(uint64_t length) {
  world.end = world.now + length;
  try { started(nullptr, 0); } catch (Finished) {}
}

// ---- 用例 ----

static void normal() {
  prepare();
  listen(second, 21 * second);
  run(23 * second);
  CHECK(clean() && world.logged("recording started") == 1 && world.logged("FAILED") == 0 && world.logged("starting again") == 0);
  CHECK(heard.old == 0 && heard.frames >= 19 * 48000 && heard.frames <= 20 * 48000 && heard.gap <= 10000);
}
static void nothingSent() {                      // 8 条读取命令都发不出去，之后也一样
  prepare();
  readsLost = ~0u;
  listen(second, 11 * second);
  run(13 * second);
  CHECK(world.logged("recording started") == 0 && world.logged("recording FAILED") >= 2 && world.logged("recording FAILED") <= 6 && heard.frames == 0 && clean());
}
static void sentAgain() {                        // 只有第一次发不出去，系统不用重新开始录音
  prepare();
  readsLost = 1;
  listen(second, 11 * second);
  run(13 * second);
  CHECK(world.logged("recording FAILED") == 1 && world.logged("recording started") == 1 && heard.frames >= 8 * 48000 && heard.old == 0 && clean());
}
static void neverHeard() {                       // ADSP 说开始了，却没有声音
  prepare();
  mute = true;
  world.at(world.now + 5 * second, [] { mute = false; });
  listen(second, 21 * second);
  run(23 * second);
  CHECK(world.logged("NO sound") >= 1 && world.logged("recording started") == 1 && heard.frames >= 10 * 48000 && clean());
}
static void goneQuiet() {                        // 录到一半没有声音了
  prepare();
  world.at(world.now + 6 * second, [] { mute = true; });
  world.at(world.now + 7 * second, [] { mute = false; chip.queued = chip.filled; });   // 手里的缓冲区都丢了
  listen(second, 21 * second);
  run(23 * second);
  CHECK(world.logged("sound stopped arriving") == 1 && world.logged("recording started") == 2 && heard.frames >= 16 * 48000 && heard.old == 0 && clean());
}
static void notReturned() {                      // 录音中有几段还不回去，剩下的不够用
  prepare();
  world.at(world.now + 6 * second, [] { readsLost = 5; });
  listen(second, 21 * second);
  run(23 * second);
  CHECK(world.logged("3 of 8 buffers") == 1 && world.logged(" 5 not returned") == 1 && world.logged("recording started") == 2 && heard.frames >= 17 * 48000 && clean());
}
static void emptyFrom(uint64_t from, uint64_t to, uint32_t bytes) {
  world.at(world.now + from, [bytes] { bytesFilled = bytes; });
  world.at(world.now + to, [] { bytesFilled = PERIOD; });
}
static void emptyAtFirst() {                     // 通知照常来，里面却一帧都没有：不算有声音
  prepare();
  emptyFrom(0, 5 * second, 0);
  listen(second, 21 * second);
  run(23 * second);
  CHECK(world.logged("NO sound") >= 1 && world.logged("recording started") == 1 && heard.frames >= 10 * 48000 && heard.old == 0 && clean());
}
static void emptyLater() {                       // 录到一半开始这样，3 个字节也不够一帧
  prepare();
  emptyFrom(6 * second, 9 * second, 3);
  listen(second, 21 * second);
  run(23 * second);
  CHECK(world.logged("sound stopped arriving") == 1 && world.logged("recording started") == 2 && heard.frames >= 14 * 48000 && clean());
}
static void trickle() {                          // 每段只有一帧：通知不断，声音其实断了
  prepare();
  emptyFrom(6 * second, 9 * second, 4);
  listen(second, 21 * second);
  run(23 * second);
  CHECK(world.logged("sound stopped arriving") == 1 && world.logged("recording started") == 2 && heard.frames >= 14 * 48000 && heard.old == 0 && clean());
}
static void hiccups() {                          // 每三秒停 0.7 秒：断断续续，但是不用重新开始
  prepare();
  for (uint64_t at = 3; at < 60; at += 3) {
    world.at(world.now + at * second, [] { mute = true; });
    world.at(world.now + at * second + 700000, [] { mute = false; });
  }
  listen(second, 61 * second);
  run(63 * second);
  CHECK(world.logged("recording started") == 1 && world.logged("sound stopped arriving") == 0 && heard.old == 0 && clean());
}
static void shorter() {                          // 每段都差一点：有多少交多少，不用重新开始
  prepare();
  emptyFrom(0, 30 * second, PERIOD * 5 / 6 + 2);
  listen(second, 21 * second);
  run(23 * second);
  CHECK(world.logged("recording started") == 1 && world.logged("starting again") == 0 && heard.frames >= 19 * 40000 && heard.frames <= 20 * 40000 && !world.logged(" 0 short"));
}
static void silence() {                          // 真的安静：照常交出去，不当成断流
  prepare();
  quiet = true;
  listen(second, 21 * second);
  run(23 * second);
  CHECK(world.logged("recording started") == 1 && world.logged("starting again") == 0 && heard.frames >= 19 * 48000 && heard.old == 0 && clean());
}
static void answerLost() {                       // 打开会话成功了，但回答没有到
  prepare();
  lost = OPEN; unanswered = true;
  listen(second, 11 * second);
  run(13 * second);
  CHECK(world.logged("recording FAILED") == 1 && world.logged("recording started") == 1 && heard.frames >= 7 * 48000 && clean());
}
static void oldSound() {                         // 停止时还有几段在路上，下一次开始以后才到
  prepare();
  world.at(world.now + 3 * second, [] { late = 800000; });
  world.at(world.now + 3 * second + 60000, [] { late = 0; });
  listen(second, 3 * second + 50000);
  listen(3 * second + 51000, 6 * second);
  run(8 * second);
  CHECK(world.logged("recording started") == 2 && heard.old == 0 && clean());
}
static uint64_t reopened;                        // 系统停止以后，第一段新的声音什么时候到
static void reopen() { mic_listen(false); recording++; mic_listen(true); heard.last = 0; reopened = world.now; }
static void atOnce() {                           // 系统停止以后立刻又开始，中间没有给驱动的线程留时间
  prepare();
  world.at(world.now + 3 * second, [] { late = 45000; });    // 这时有四五段在路上
  world.at(world.now + 3 * second + 200000, [] { reopen(); late = 0; });
  world.at(world.now + 3 * second + 700000, [] { CHECK(heard.last && heard.frames); });
  listen(second, 6 * second);
  run(8 * second);
  CHECK(world.logged("recording started") == 2 && world.logged("FAILED") == 0 && heard.old == 0 && clean());
}
static void whileStarting() {                    // 在开始的过程中停止又开始，每次早晚不同
  prepare();
  for (uint64_t i = 0; i < 300; i++) {
    listen(second + i * second, 0);
    world.at(world.now + second + i * second + i * 200, reopen);
    world.at(world.now + second + i * second + second / 2, [] { CHECK(heard.last); });
    listen(second + i * second + second / 2 + 1, second + i * second + second / 2 + 100000);
  }
  run(303 * second);
  CHECK(world.logged("FAILED") == 0 && world.logged("starting again") == 0 && heard.old == 0 && clean());
}
static void twice(uint64_t later) {              // 每次写满都通知两次：只交出去一次，也只还一次
  prepare();
  again = later;
  listen(second, 21 * second);
  run(23 * second);
  CHECK(world.logged("recording started") == 1 && heard.old == 0 && heard.frames >= 19 * 48000 && heard.frames <= 20 * 48000 && clean());
}
static void twiceSoon() { twice(3000); }
static void twiceLate() { twice(65000); }
static void often() {                            // 反复开始和停止，间隔长短不一
  prepare();
  uint32_t seed = 5;
  uint64_t at = second;
  for (int i = 0; i < 400; i++) {
    seed = seed * 1103515245 + 12345;
    world.at(world.now + at, [i] { mic_listen(i % 2 == 0); recording += i % 2; });
    at += (seed >> 16) % 8 ? (seed >> 19) % 200000 : 3 * second;
  }
  run(at + 5 * second);
  CHECK(heard.old == 0 && clean() && heard.last < world.end - 4 * second && world.logged("FAILED") == 0 && world.logged("starting again") == 0);
}
static void selfTest() {                         // 第 7 级：做完以后恢复原状，增益是平时的值
  world.send = toAdsp;
  CHECK(!mic_prepare(7, sink, nullptr) && clean());
  size_t loud = 0, normal = 0;
  for (size_t i = 0; i < world.log.size(); i++) {
    if (world.log[i].find("gain 18 dB: 48") != std::string::npos) loud = i;
    if (world.log[i].find("gain 1 dB again: 48") != std::string::npos) normal = i;
  }
  CHECK(loud && normal > loud && world.registers[TX_MACRO_BASE + 0x40C] == 1 && world.registers[TX_MACRO_BASE + 0x48C] == 1);
}

int main() {
  static const struct { const char *name; void (*body)(); } cases[] = {
    {"正常录音", normal}, {"读取命令都发不出去", nothingSent}, {"第一次发不出去", sentAgain}, {"开始了却没有声音", neverHeard}, {"录到一半没有声音", goneQuiet},
    {"缓冲区还不回去", notReturned}, {"回答丢失", answerLost}, {"通知里没有声音", emptyAtFirst}, {"录到一半只有空的", emptyLater},
    {"每段只有一帧", trickle}, {"时断时续", hiccups}, {"每段都不满", shorter}, {"完全安静", silence}, {"迟到的旧声音", oldSound}, {"停止以后立刻开始", atOnce}, {"开始的途中停止", whileStarting},
    {"通知两次", twiceSoon}, {"隔很久再通知一次", twiceLate}, {"反复启停", often}, {"自检", selfTest},
  };
  int bad = 0;
  for (const auto &c : cases) {                  // 驱动的状态是全局变量，每个用例用一个新的进程
    fflush(stdout);
    const pid_t child = fork();
    if (!child) { running = c.name; c.body(); _exit(0); }
    int status = 0;
    waitpid(child, &status, 0);
    if (status) { bad++; printf("%s 没有通过\n", c.name); }
  }
  if (!bad) puts("Microphone 通过");
  return bad != 0;
}
