// 真正的 Gts7lDsp.cpp：两颗处理器的启动互不耽误。硬件和通道由这里模仿，线程是真的
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include "DspSensors.h"
#include "check.h"
#define exit _Exit                                 // 没有通过时还有线程在等，正常退出会一直等它们

extern "C" void gts7l_dsp_start(void);
extern "C" const uint8_t gts7l_dsp_slpi_start[1] = {}, gts7l_dsp_slpi_end[1] = {}, gts7l_dsp_adsp_start[1] = {}, gts7l_dsp_adsp_end[1] = {};
struct smem dsp::shared;
const char *process_state_name(uint32_t) { return ""; }

static std::mutex guard;
static std::condition_variable changed;
static bool hung[2], sensorsFail, audioFails;      // hung：这一颗一直不就绪。下标同 Processor
static int inside, most, votes, up[2], steps;
static void sharedWork(int milliseconds = 5) {
  { std::lock_guard<std::mutex> hold(guard); most = std::max(most, ++inside); steps++; }
  std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
  std::lock_guard<std::mutex> hold(guard);
  inside--;
}
static int number(const dsp::Facts &facts) { return facts.sensorSupply; }

namespace dsp {
bool openShared() { sharedWork(); return true; }
bool openInterrupts(void (*)(unsigned, unsigned)) { sharedWork(); return true; }
void logPower(const Facts &) { sharedWork(); }
bool requestPower(const Facts &) { sharedWork(); std::lock_guard<std::mutex> hold(guard); votes++; return true; }
void releasePower(const Facts &) { std::lock_guard<std::mutex> hold(guard); votes--; }
bool startProcessor(const Facts &facts) { sharedWork(30); return !(number(facts) ? sensorsFail : audioFails); }
bool startFileServer(Link *) { return false; }
bool startSensors(Link *) { return false; }
bool startThread(thread_continue_t body, void *context) { std::thread([=] { body(context, 0); }).detach(); return true; }
bool Link::openStates() { return true; }
bool Link::running(uint32_t *state) { *state = 0; return false; }
bool Link::waitReady(unsigned) {
  std::unique_lock<std::mutex> hold(guard);
  changed.wait(hold, [this] { return !hung[number(*facts)]; });
  up[number(*facts)]++;
  return true;
}
bool Link::openGlink() { return true; }
bool Link::openNetwork() { return true; }
unsigned Link::waitProcess(unsigned) { return 0; }
void Link::interrupted(unsigned) {}
DspChannel *Link::open(const char *, const struct glink_need *, unsigned, DspReceive, void *, bool) { return nullptr; }
}  // namespace dsp

// 5 秒以内没有返回就是被拖住了
static bool startsInTime(Processor which, bool expected) {
  struct Result { std::mutex m; std::condition_variable c; bool done = false, up = false; };
  auto *r = new Result;                              // 被拖住的线程以后还会用到，不释放
  std::thread([=] { const bool ok = dsp_start(which); std::lock_guard<std::mutex> hold(r->m); r->up = ok; r->done = true; r->c.notify_all(); }).detach();
  std::unique_lock<std::mutex> hold(r->m);
  return r->c.wait_for(hold, std::chrono::seconds(5), [=] { return r->done; }) && r->up == expected;
}
static int count(int *value) { std::lock_guard<std::mutex> hold(guard); return *value; }

int main(int argc, char **argv) {
  const int which = argc > 1 ? atoi(argv[1]) : 0;
  if (which == 0) {                                  // 传感器处理器一直不就绪，音频照样能用；它好了以后也能用
    hung[1] = true;
    gts7l_dsp_start();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(startsInTime(Processor::audio, true));
    { std::lock_guard<std::mutex> hold(guard); hung[1] = false; changed.notify_all(); }
    CHECK(startsInTime(Processor::sensors, true));
  } else if (which == 1) {                           // 反过来
    hung[0] = true;
    gts7l_dsp_start();
    CHECK(startsInTime(Processor::sensors, true));
    { std::lock_guard<std::mutex> hold(guard); hung[0] = false; changed.notify_all(); }
    CHECK(startsInTime(Processor::audio, true));
  } else {                                           // 一颗启动失败：供电撤销一次，另一颗照常，失败的不再试
    sensorsFail = true;
    gts7l_dsp_start();
    CHECK(startsInTime(Processor::audio, true) && startsInTime(Processor::sensors, false) && startsInTime(Processor::sensors, false));
    CHECK(count(&votes) == 1 && count(&up[1]) == 0);
  }
  // 几个线程同时要，只启动一次；共用的步骤从不同时进行
  for (int i = 0; i < 8; i++) CHECK(startsInTime(i & 1 ? Processor::audio : Processor::sensors, which < 2 || i & 1));
  CHECK(count(&up[0]) == 1 && count(&most) == 1);
  printf("start %d: %d checks passed\n", which, checks);
  fflush(stdout);
  _Exit(0);
}
