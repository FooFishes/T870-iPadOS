// 真正的 DspLink.cpp：一个主人停住、发送堵住时，别的消息照常处理。GLINK 由这里模仿，线程是真的，时间比真的快
#include <deque>
#include <string>
#include <vector>
#include "link_fakes.h"
#include "DspLink.h"
#include "DspWords.h"
#include "check.h"
#define exit _Exit                                 // 没有通过时还有线程在运行

// ---- 模仿的协处理器 ----

struct Packet { int channel; std::vector<uint8_t> data; };
static std::mutex guard;                           // 保护下面几个
static std::deque<Packet> inbox;                   // 发给我们、还没有取的
static std::vector<Packet> outbox;                 // 我们发出的
static bool closed[GLINK_CHANNELS];                // 对方收不下
static dsp::Facts facts = {};
static dsp::Link slpi;
extern "C" {
void glink_begin(struct glink *g) { __atomic_store_n(&g->connected, 1, __ATOMIC_RELEASE); }
int glink_open(struct glink *g, const char *name, const struct glink_need *, unsigned) {
  int i = 0;
  while (g->channels[i].used) i++;
  g->channels[i].used = g->channels[i].wanted = 1;
  strcpy(g->channels[i].name, name);
  return i;
}
int glink_ready(const struct glink *, int channel) { return channel >= 0; }
unsigned glink_poll(struct glink *g) {
  std::deque<Packet> now;
  bool more;
  {
    std::lock_guard<std::mutex> hold(guard);
    for (; now.size() < 32 && !inbox.empty(); inbox.pop_front()) now.push_back(std::move(inbox.front()));   // 共享内存里放得下的
    more = !inbox.empty();
  }
  for (const Packet &p : now) { g->commandsIn++; g->channels[p.channel].received++; g->events.receive(g->events.context, p.channel, p.data.data(), p.data.size()); }
  if (more) slpi.interrupted(0);
  return static_cast<unsigned>(now.size());
}
int glink_room(struct glink *, int channel, uint32_t) { std::lock_guard<std::mutex> hold(guard); return !closed[channel]; }
int glink_send_some(struct glink *g, int channel, struct glink_send *s) {
  std::lock_guard<std::mutex> hold(guard);
  if (closed[channel]) return 0;
  outbox.push_back({channel, {s->data, s->data + s->size}});
  g->commandsOut++;
  return 1;
}
}
namespace dsp {
struct smem shared;
volatile uint32_t *sharedItem(unsigned, unsigned item, uint32_t, bool, uint32_t *length) {
  static uint32_t memory[3][64];
  if (item < 478 || item > 480) return nullptr;
  if (length) *length = sizeof memory[0];
  return memory[item - 478];
}
void listen(unsigned, unsigned) {}
void kick(unsigned, unsigned) {}
void releasePower(const Facts &) {}
}
extern "C" int smem_find(const struct smem *, unsigned, unsigned, uint32_t *, uint32_t *) { return 0; }

static constexpr int network = 0;                  // 最先打开的通道
static constexpr uint32_t sensorPort = 0x4001;
static void arrive(int channel, std::vector<uint8_t> data) {
  { std::lock_guard<std::mutex> hold(guard); inbox.push_back({channel, std::move(data)}); }
  slpi.interrupted(0);
}
static void packet(uint32_t type, uint32_t port, bool confirm, const std::vector<uint8_t> &data) {
  std::vector<uint8_t> m(QRTR_HEADER + data.size() + 3);
  const struct qrtr_packet p = {type, 9, type == QRTR_DATA ? 77 : qrtr_control_port, 1, port, confirm, static_cast<uint32_t>(data.size()), data.data()};
  m.resize(qrtr_write(m.data(), m.size(), &p));
  arrive(network, m);
}
static void service(uint32_t number) {
  std::vector<uint8_t> body(QRTR_CONTROL);
  const uint32_t words[] = {QRTR_NEW_SERVER, number, 1, 9, 77};
  for (unsigned i = 0; i < 5; i++) dsp_put32(&body[4 * i], words[i]);
  packet(QRTR_NEW_SERVER, qrtr_control_port, false, body);
}
// 一条数据：第一个字节说明是哪一种，后面是编号
static void data(char kind, uint32_t number, bool confirm = false, size_t size = 200) {
  std::vector<uint8_t> body(size);
  body[0] = static_cast<uint8_t>(kind);
  dsp_put32(&body[4], number);
  packet(QRTR_DATA, sensorPort, confirm, body);
}
static unsigned sent(int channel, uint32_t type) {
  std::lock_guard<std::mutex> hold(guard);
  unsigned n = 0;
  for (const Packet &p : outbox) n += p.channel == channel && (channel != network || dsp_get32(&p.data[4]) == type);
  return n;
}
static void close(int channel, bool shut) { std::lock_guard<std::mutex> hold(guard); closed[channel] = shut; }

// ---- 主人 ----

struct Got { char kind; uint32_t number, missed; };
static std::vector<Got> got;                       // 由 guard 保护
static std::atomic<bool> stuck[2];                 // 样本的主人停住；控制消息的主人停住
static std::atomic<unsigned> replies, slowOnes;
static enum message_kind sort(void *, const struct qrtr_packet *p, uint64_t) {
  return p->data[0] == 'a' ? MESSAGE_ORDERED : p->data[0] == 'l' ? MESSAGE_LATEST : p->data[0] == 'm' ? MESSAGE_KEPT : MESSAGE_CONTROL;
}
static void receive(void *, const struct qrtr_packet *p, const dsp::Delivery &d) {
  const char kind = static_cast<char>(p->data[0]);
  CHECK(!locksHeld && p->fromPort == 77);
  while (stuck[kind == 'c']) IOSleep(5);
  std::lock_guard<std::mutex> hold(guard);
  got.push_back({kind, dsp_get32(p->data + 4), d.missed});
}
static std::vector<Got> gotOf(char kind) {
  std::lock_guard<std::mutex> hold(guard);
  std::vector<Got> r;
  for (const Got &g : got) if (g.kind == kind) r.push_back(g);
  return r;
}
template <class F> static bool within(unsigned milliseconds, F condition) {       // 模拟的毫秒数
  for (unsigned i = 0; i < milliseconds; i += 10) { if (condition()) return true; IOSleep(10); }
  return condition();
}
static DspChannel *rpc, *own;
static void start(bool canSend = true) {
  static const struct glink_need need[] = {{64, 1}};
  close(network, !canSend);
  facts.name = "slpi";
  facts.node = 9;
  facts.processes[0].name = "sensors";
  slpi.facts = &facts;
  CHECK(slpi.openGlink() && slpi.openNetwork());
  rpc = slpi.open("rpc", need, 1, [](void *, const void *, size_t) { CHECK(!locksHeld); replies++; }, nullptr);
  own = slpi.open("audio", need, 1, [](void *, const void *, size_t) { CHECK(!locksHeld); while (stuck[0]) IOSleep(5); slowOnes++; }, nullptr, true);
  CHECK(rpc && own && slpi.listen(sensorPort, sort, receive, nullptr));
  service(400);
  CHECK(within(2000, [] { struct qrtr_service found; return slpi.findService(400, &found); }) && within(2000, [=] { return sent(network, QRTR_HELLO) == canSend; }));
}
// 别的都照常：查找服务、发送请求、收回答、收控制消息
static void othersWork(uint32_t number) {
  static struct qrtr_service found;
  static const uint8_t request[8] = {1};
  static std::atomic<bool> asked;
  const unsigned before = replies;
  asked = false;
  std::thread([] { asked = slpi.findService(400, &found) && slpi.sendTo(found, sensorPort, request, sizeof request); }).detach();
  arrive(rpc->number, {1, 2, 3, 4});
  data('c', number);
  CHECK(within(5000, [] { return asked.load(); }));
  CHECK(within(5000, [=] { return replies == before + 1 && !gotOf('c').empty() && gotOf('c').back().number == number; }));
}

// ---- 用例 ----

static void stuckOwner() {                         // HID 停住，样本不断地来
  start();
  const size_t before = allocated;
  stuck[0] = true;
  for (uint32_t i = 1; i <= 5000; i++) {
    data('a', i);
    if (i % 10 == 0) data('l', i);
    if (i % 100 == 0) data('m', i);
    if (i % 1000 == 0) othersWork(i);
  }
  IOSleep(200);
  CHECK(allocated - before < (size_t{MESSAGE_LIMIT} + 50 * 512));       // 占的内存有上限
  stuck[0] = false;
  CHECK(within(5000, [] { const auto a = gotOf('a'); return !a.empty() && a.back().number == 5000 && gotOf('m').size() == 50 && gotOf('l').back().number == 5000; }));
  uint32_t last = 0;
  size_t missed = 0;
  for (const Got &g : gotOf('a')) { CHECK(g.number > last); last = g.number; missed += g.missed; }
  for (const Got &g : gotOf('m')) missed += g.missed;                      // 缺口由同一端口的下一条说明，不管那是哪一种
  for (const Got &g : gotOf('l')) missed += g.missed;
  CHECK(missed && missed + gotOf('a').size() == 5000 && gotOf('l').size() <= 3 && gotOf('c').size() == 5);
  CHECK(within(1000, [=] { return allocated == before; }));
  // 之后一份不少
  for (uint32_t i = 5001; i <= 5100; i++) data('a', i);
  CHECK(within(1000, [] { return gotOf('a').back().number == 5100; }) && gotOf('a')[gotOf('a').size() - 100].number == 5001);
}
static void ownLane() {                            // 别的驱动自己的通道停住，消息网络和回答不受影响，它自己的一条不少
  start();
  stuck[0] = true;
  for (int i = 0; i < 1000; i++) arrive(own->number, std::vector<uint8_t>(64));
  othersWork(1);
  stuck[0] = false;
  CHECK(within(2000, [] { return slowOnes == 1000; }));
}
static void sendingBlocked() {                     // 网络一时发不出去：收到的照常处理，欠着的问候和确认以后补上
  start(false);
  static std::atomic<bool> busy{true};
  std::thread([] {                                 // 一直有人在发，每次等约 1 秒
    static const uint8_t request[8] = {1};
    struct qrtr_service found;
    while (busy) if (!slpi.findService(400, &found) || !slpi.sendTo(found, sensorPort, request, sizeof request)) IOSleep(1);
  }).detach();
  unsigned slow = 0;
  for (uint32_t i = 1; i <= 100; i++) {
    const uint64_t since = mach_absolute_time();
    data('c', i, true);
    arrive(rpc->number, {1});
    CHECK(within(20000, [=] { return !gotOf('c').empty() && gotOf('c').back().number == i && replies == i; }));
    slow += (mach_absolute_time() - since) / NSEC_PER_MSEC > 500;
  }
  CHECK(!slpi.canSend(8));
  CHECK(slow < 20 && !sent(network, QRTR_HELLO) && gotOf('c').size() == 100);
  close(network, false);
  CHECK(within(60000, [] { return sent(network, QRTR_HELLO) == 1 && sent(network, QRTR_RESUME) >= 1 && sent(network, QRTR_DATA); }));
  CHECK(slpi.canSend(8));
  std::lock_guard<std::mutex> hold(guard);
  CHECK(dsp_get32(&outbox[0].data[4]) == QRTR_HELLO);     // 问候总是第一条
}
static void nothingDropped() {                     // 控制消息的主人停住很久：不取更多的，但是一条不丢
  start();
  const size_t before = allocated;
  stuck[1] = true;
  for (uint32_t i = 1; i <= 3000; i++) { data('c', i, false, 1000); if (i % 100 == 0) IOSleep(20); }
  IOSleep(500);
  CHECK(allocated - before < 512u << 10);
  stuck[1] = false;
  CHECK(within(20000, [] { return gotOf('c').size() == 3000; }));
  uint32_t last = 0;
  for (const Got &g : gotOf('c')) { CHECK(g.number == last + 1); last++; }
}

int main(int argc, char **argv) {
  static void (*const cases[])() = {stuckOwner, ownLane, sendingBlocked, nothingDropped};
  const int which = argc > 1 ? atoi(argv[1]) : 0;
  cases[which]();
  printf("link %d: %d checks passed\n", which, __atomic_load_n(&checks, __ATOMIC_RELAXED));
  fflush(stdout);
  _Exit(0);
}
