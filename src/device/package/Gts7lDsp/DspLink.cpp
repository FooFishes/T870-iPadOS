// SPDX-License-Identifier: MIT
#include <kern/clock.h>
#include "../Common/Registers.h"
#include "DspLink.h"
#include "DspWords.h"
#include "Smp2p.h"

#define LOG(format, ...) IOLog("Gts7lDsp: " format "\n", ##__VA_ARGS__)

namespace dsp {
void pauseThread(int *awake, unsigned milliseconds) {
  assert_wait_timeout(awake, THREAD_UNINT, milliseconds, NSEC_PER_MSEC);
  if (__atomic_exchange_n(awake, 0, __ATOMIC_ACQ_REL)) clear_wait(current_thread(), THREAD_AWAKENED);
  thread_block(THREAD_CONTINUE_NULL);
}
void wakeThread(int *awake) {
  __atomic_store_n(awake, 1, __ATOMIC_RELEASE);
  thread_wakeup(awake);
}
bool startThread(thread_continue_t body, void *context) {
  thread_t thread = THREAD_NULL;
  if (kernel_thread_start(body, context, &thread) != KERN_SUCCESS) return false;
  thread_deallocate(thread);
  return true;
}
}  // namespace dsp
using namespace dsp;

namespace {
constexpr unsigned localHost = 0;
constexpr uint32_t pipeDescriptor = 478, pipeOut = 479, pipeIn = 480, pipeBytes = 16384;   // 公共内存里的编号（qcom_glink_smem.c）
constexpr uint32_t statePort = 0x4010, locatorPort = 0x4020;     // 我们在消息网络里的端口，传感器用 0x4001 到 0x4005
constexpr uint32_t errorLog = 611;            // SLPI 固件在初始化的第 1 组里建立，出错时把经过写在里面
}

// ---- 状态位 ----

void Link::interrupted(unsigned signal) {
  __atomic_fetch_or(&pending, 1u << (signal & 31), __ATOMIC_RELEASE);
  __atomic_fetch_add(&interrupts, 1, __ATOMIC_RELAXED);
  wakeThread(&linkAwake);
}
bool Link::running(uint32_t *state) {
  if (!stateIn) stateIn = sharedItem(facts->host, smp2p_item(facts->host, localHost), SMP2P_HEADER, false, nullptr);
  *state = 0;
  return stateIn && smp2p_read(stateIn, "slave-kernel", state) && *state & SMP2P_READY && !(*state & SMP2P_FATAL);
}
bool Link::openStates() {
  uint32_t state;
  if (stateOut) return true;
  volatile uint32_t *item = sharedItem(facts->host, smp2p_item(localHost, facts->host), SMP2P_BYTES, true, nullptr);
  if (!item) return false;
  // 编号的含义见设备树的 qcom,smp2p-dsps 和 qcom,smp2p-lpass
  smp2p_prepare(item, localHost, facts->host);
  smp2p_add(item, "master-kernel");
  if (facts->sensorSupply) smp2p_set(item, smp2p_add(item, "sleepstate"), SMP2P_AWAKE); else smp2p_add(item, "rdbg");
  smp2p_publish(item);
  stateOut = item;
  dsp::listen(facts->client, signalState);
  kick(facts->client, signalState);
  LOG("%s: our state is published, theirs %s", facts->name, running(&state) ? "is ready" : "is not ready");
  return true;
}
void Link::logCrash() {
  uint32_t length = 0;
  const volatile uint32_t *text = sharedItem(SMEM_GLOBAL, facts->crash, 4, false, &length);
  if (!text) text = sharedItem(facts->host, facts->crash, 4, false, &length);
  if (!text) { LOG("%s: no crash reason", facts->name); return; }
  char line[129];
  uint32_t n = 0;
  for (; n < 128 && n < length; n++) {
    const char c = static_cast<char>(text[n / 4] >> 8 * (n & 3));
    if (!c) break;
    line[n] = c < 32 || c > 126 ? ' ' : c;
  }
  line[n] = 0;
  LOG("%s: crash reason: %s", facts->name, n ? line : "(empty)");
  // 错误记录是多行文字，只有真的出错时才有内容
  text = sharedItem(facts->host, errorLog, 4, false, &length);
  unsigned lines = 0;
  n = 0;
  for (uint32_t i = 0; text && i < length && lines < 40; i++) {
    const char c = static_cast<char>(text[i / 4] >> 8 * (i & 3));
    if (c >= 32 && c <= 126) line[n++] = c;
    if (n && (!c || c == '\n' || n == 128)) { line[n] = 0; LOG("%s: error log: %s", facts->name, line); lines++; n = 0; }
    if (!c) break;
  }
}
void Link::logStates(const char *whose, const volatile uint32_t *block) {
  if (!block) { LOG("%s: %s state block is missing", facts->name, whose); return; }
  LOG("%s: %s state block: %08x %08x %08x %08x %08x", facts->name, whose, block[0], block[1], block[2], block[3], block[4]);
  char name[17];
  uint32_t value;
  for (unsigned i = 0; smp2p_entry(block, i, name, &value); i++) LOG("%s: %s state %s = %x", facts->name, whose, name, value);
}
// 看它在公共内存里建了什么，可以知道启动走到了哪里。SLPI 固件的顺序：478、480、608、613 在第 0 组，611 在第 1 组；
// 430（SMP2P）要等我们的那一项，由单独的线程处理，不影响其他各组
void Link::logItems() {
  char line[200];
  const unsigned hosts[2] = {facts->host, SMEM_GLOBAL};
  for (const unsigned host : hosts) {
    int at = 0;
    for (unsigned item = 0; item < shared.items; item++) {
      uint32_t offset, size;
      if (!smem_find(&shared, host, item, &offset, &size)) continue;
      at += snprintf(line + at, sizeof line - at, " %u:%u", item, size);
      if (at > 180) { LOG("%s: items with %x:%s", facts->name, host, line); at = 0; }
    }
    if (at) LOG("%s: items with %x:%s", facts->name, host, line);
  }
  logStates("our", stateOut);
  logStates("its", stateIn);
  // 睡过说明它启动完了，在等事情做。时间是它自己的计数器，我们的读法（CNTVCT）和它差一个不知道的数，不能直接比较
  if (const volatile uint32_t *sleep = sharedItem(facts->host, facts->sleep, 32, false, nullptr))
    LOG("%s: slept %u times, last from %llu to %llu", facts->name, sleep[1], static_cast<uint64_t>(sleep[3]) << 32 | sleep[2], static_cast<uint64_t>(sleep[5]) << 32 | sleep[4]);
}
void Link::checkState() {
  uint32_t state = 0;
  if (stateIn && stateOut && smp2p_answer_restart(stateOut, stateIn)) kick(facts->client, signalState);
  running(&state);
  if (state == stateSeen) return;
  LOG("%s: state %x -> %x%s%s%s%s", facts->name, stateSeen, state, state & SMP2P_FATAL ? " fatal" : "", state & SMP2P_READY ? " ready" : "",
      state & SMP2P_HANDOVER ? " handover" : "", state & SMP2P_STOPPED ? " stopped" : "");
  stateSeen = state;
  if (state & SMP2P_FATAL) { failed = true; logCrash(); }
}
bool Link::waitReady(unsigned milliseconds) {
  uint32_t state = 0;
  unsigned waited = 0;
  for (; waited < milliseconds && !running(&state) && !(state & SMP2P_FATAL); waited += 10) IOSleep(10);
  LOG("%s: waited %u ms", facts->name, waited);
  checkState();
  if (verbose || !(state & SMP2P_READY)) logItems();
  if (!(state & SMP2P_READY) || state & SMP2P_FATAL) { LOG("%s: not ready after %u ms, state %x", facts->name, milliseconds, state); logCrash(); return false; }
  // 处理器自己提出供电请求之后，我们的就可以撤销
  for (unsigned i = 0; i < 2000 && !(state & SMP2P_HANDOVER); i += 10) { IOSleep(10); running(&state); }
  checkState();
  if (state & SMP2P_HANDOVER && !powerReleased) { powerReleased = true; releasePower(*facts); }
  return true;
}

// ---- GLINK ----

// 每个通道最初几条消息的内容。消息网络另有自己的日志
void Link::logMessage(const char *what, int channel, const uint8_t *data, size_t size) {
  if (!verbose || (networkChannel && networkChannel->number == channel)) return;
  char line[100];
  int at = 0;
  for (size_t i = 0; i < size && i < 40; i++) at += snprintf(line + at, sizeof line - at, i && !(i & 3) ? " %02x" : "%02x", data[i]);
  LOG("%s: %s %s, %zu bytes: %s", facts->name, glink->channels[channel].name, what, size, line);
}
// 测试时每 5 秒看一次有没有消息来往，用来区分“没有发出”“对方没有处理”“对方没有回答”
void Link::logTraffic() {
  const struct glink &g = *glink;
  LOG("%s: traffic: %u interrupts, %u commands in, %u out, %u waiting; out %x/%x, in %x/%x", facts->name, __atomic_load_n(&interrupts, __ATOMIC_RELAXED), g.commandsIn,
      g.commandsOut, g.queueCount, *g.out.head, *g.out.tail, *g.in.head, *g.in.tail);
  for (const struct glink_channel &c : g.channels) {
    if (!c.wanted) continue;
    unsigned busy = 0;
    for (uint32_t i = 0; i < c.theirsCount; i++) busy += c.theirs[i].size >> 31;
    LOG("%s: traffic: %s: sent %u, handled %u, received %u; their buffers %u, %u in use; ours %u", facts->name, c.name, c.sent, c.returned, c.received, c.theirsCount, busy, c.oursCount);
  }
}

// 收到的消息在这里复制一份，由另一个线程交给主人。运行时已经持有 lock
static void received(void *context, int channel, const uint8_t *data, size_t size) {
  auto *link = static_cast<Link *>(context);
  if (link->glink->channels[channel].received <= 4) link->logMessage("received", channel, data, size);
  if (!link->channels[channel].receive) return;
  auto *message = static_cast<Link::Message *>(IOMallocData(sizeof(Link::Message) + size));
  if (!message) { LOG("%s: no memory for a message", link->facts->name); return; }
  message->next = nullptr;
  message->channel = channel;
  message->size = static_cast<uint32_t>(size);
  memcpy(message + 1, data, size);
  if (link->last) link->last->next = message; else link->first = message;
  link->last = message;
  wakeThread(&link->queueAwake);
}
void Link::runQueue(void *self, wait_result_t) {
  auto *link = static_cast<Link *>(self);
  for (;;) {
    IOLockLock(link->lock);
    Message *message = link->first;
    if (message) { link->first = message->next; if (!link->first) link->last = nullptr; }
    IOLockUnlock(link->lock);
    if (!message) { pauseThread(&link->queueAwake, 1000); continue; }
    const DspChannel &channel = link->channels[message->channel];
    channel.receive(channel.context, message + 1, message->size);
    IOFreeData(message, sizeof(Message) + message->size);
  }
}
void Link::runLink(void *self, wait_result_t) {
  auto *link = static_cast<Link *>(self);
  bool told = false;
  unsigned reports = 0;
  uint32_t shown = 0;
  uint64_t next = 0;
  for (;;) {
    // 有中断时很快处理；中断不来时每 20 毫秒也看一次
    pauseThread(&link->linkAwake, 20);
    __atomic_exchange_n(&link->pending, 0, __ATOMIC_ACQ_REL);
    link->checkState();
    if (link->failed) continue;
    IOLockLock(link->lock);
    glink_poll(link->glink);
    const uint32_t broken = link->glink->broken, dropped = link->glink->dropped, last = link->glink->last;
    link->glink->dropped = 0;
    if (link->verbose && reports < 24 && mach_absolute_time() >= next) {
      clock_interval_to_deadline(5, kSecondScale, &next);
      if (link->glink->commandsIn + link->glink->commandsOut != shown) { shown = link->glink->commandsIn + link->glink->commandsOut; reports++; link->logTraffic(); }
    }
    IOLockUnlock(link->lock);
    if (dropped) LOG("%s: %u link commands dropped, last %u", link->facts->name, dropped, last);
    if (broken && !told) { told = true; LOG("%s: the link stopped, reason %u", link->facts->name, broken); }
  }
}

bool Link::openGlink() {
  if (glink) return true;
  uint32_t outBytes = 0, inBytes = 0;
  volatile uint32_t *descriptor = sharedItem(facts->host, pipeDescriptor, 32, true, nullptr);
  volatile uint32_t *out = sharedItem(facts->host, pipeOut, pipeBytes, true, &outBytes), *in = nullptr;
  // 另一半由协处理器建立
  for (unsigned i = 0; descriptor && out && !in && i < 500; i++) if (!(in = sharedItem(facts->host, pipeIn, 64, false, &inBytes))) IOSleep(10);
  if (!in || inBytes & 7) { LOG("%s: link memory %d %d %d, %u bytes", facts->name, descriptor != nullptr, out != nullptr, in != nullptr, inBytes); return false; }
  LOG("%s: link: out %u bytes at %x/%x, in %u bytes at %x/%x", facts->name, pipeBytes, descriptor[1], descriptor[0], inBytes, descriptor[3], descriptor[2]);
  auto *g = static_cast<struct glink *>(IOMallocZeroData(sizeof(struct glink)));
  if (!lock) lock = IOLockAlloc();
  if (!g || !lock) return false;
  g->out = {out, descriptor + 1, descriptor + 0, pipeBytes};
  g->in = {in, descriptor + 3, descriptor + 2, inBytes};
  g->events.context = this;
  g->events.kick = [](void *context) { kick(static_cast<Link *>(context)->facts->client, signalLink); };
  g->events.allocate = [](void *, size_t bytes) { return IOMallocData(bytes); };
  g->events.offered = [](void *context, const char *name) { LOG("%s: channel %s", static_cast<Link *>(context)->facts->name, name); };
  g->events.receive = received;
  glink = g;
  dsp::listen(facts->client, signalLink);
  IOLockLock(lock);
  glink_begin(glink);
  IOLockUnlock(lock);
  if (!startThread(runLink, this) || !startThread(runQueue, this)) return false;
  for (unsigned i = 0; i < 2000 && !__atomic_load_n(&glink->connected, __ATOMIC_ACQUIRE); i += 5) IOSleep(5);
  LOG("%s: link %s, features %x", facts->name, glink->connected ? "is up" : "does not answer", glink->features);
  return glink->connected;
}

DspChannel *Link::open(const char *name, const struct glink_need *need, unsigned groups, DspReceive receive, void *context) {
  if (!glink || failed) return nullptr;
  IOLock *sending = IOLockAlloc();
  if (!sending) return nullptr;
  IOLockLock(lock);
  const int number = glink_open(glink, name, need, groups);
  if (number >= 0) channels[number] = {this, number, receive, context, sending, false};
  bool ready = number >= 0 && glink_ready(glink, number);
  IOLockUnlock(lock);
  if (number < 0) { IOLockFree(sending); LOG("%s: cannot open %s", facts->name, name); return nullptr; }
  for (unsigned i = 0; i < 5000 && !ready && !failed; i += 5) {
    IOSleep(5);
    IOLockLock(lock);
    ready = glink_ready(glink, number);
    IOLockUnlock(lock);
  }
  LOG("%s: channel %s %s", facts->name, name, ready ? "is open" : "did not open");
  return ready ? &channels[number] : nullptr;
}

bool dsp_send(DspChannel *channel, const void *data, size_t size) {
  if (!channel || !size || size > 1u << 20) return false;
  Link *link = channel->link;
  struct glink_send send = {static_cast<const uint8_t *>(data), static_cast<uint32_t>(size), 0, 0, 0};
  IOLockLock(channel->sending);
  int result = channel->broken ? -1 : 0;
  // 对方一时收不下就等一会儿。已经写了一部分的消息不能放弃，多等一些
  for (unsigned waited = 0; !result && !link->failed && waited < (send.sent ? 5000u : 1000u); waited++) {
    IOLockLock(link->lock);
    result = glink_send_some(link->glink, channel->number, &send);
    if (result > 0 && link->glink->channels[channel->number].sent <= 4) link->logMessage("sent", channel->number, send.data, size);
    IOLockUnlock(link->lock);
    if (!result) IOSleep(1);
  }
  if (result <= 0) {
    if (send.sent) channel->broken = true;
    LOG("%s: %zu bytes for channel %d not sent, %u written", link->facts->name, size, channel->number, send.sent);
  }
  IOLockUnlock(channel->sending);
  return result > 0;
}

// ---- 消息网络 ----

bool Link::openNetwork() {
  if (networkChannel) return true;
  static const struct glink_need need[] = {{0x800, 5}, {0x2000, 3}, {0x4400, 2}};   // 设备树的 qcom,intents
  if (!networkLock && !(networkLock = IOLockAlloc())) return false;
  network.context = this;
  network.remote = 0xffffffff;
  network.send = [](void *context, const uint8_t *message, size_t bytes) -> int {
    auto *link = static_cast<Link *>(context);
    const bool sent = dsp_send(link->networkChannel, message, bytes);
    if (!sent) wakeThread(&link->watchAwake);        // 让 runWatch 过一会儿补上
    return sent;
  };
  network.receive = [](void *context, const struct qrtr_packet *packet) {
    for (const Port &port : static_cast<Link *>(context)->ports)
      if (port.receive && port.number == packet->toPort) port.receive(port.context, packet);
  };
  network.changed = [](void *context, const struct qrtr_service *s, int present) {
    LOG("%s: service %u version %u instance %u at %u:%u %s", static_cast<Link *>(context)->facts->name, s->service, s->instance & 0xff, s->instance >> 8, s->node, s->port, present ? "appeared" : "is gone");
  };
  // 打开通道后马上会有消息，它们在 networkLock 上等到 networkChannel 设好
  IOLockLock(networkLock);
  networkChannel = open("IPCRTR", need, 3, [](void *context, const void *data, size_t size) {
    auto *link = static_cast<Link *>(context);
    IOLockLock(link->networkLock);
    if (link->networkChannel) qrtr_handle(&link->network, static_cast<const uint8_t *>(data), size);
    IOLockUnlock(link->networkLock);
  }, this);
  if (networkChannel) { network.remote = facts->node; if (!qrtr_hello(&network)) LOG("%s: greeting NOT sent, trying again later", facts->name); }
  IOLockUnlock(networkLock);
  if (!networkChannel) return false;
  listen(statePort, processMessage, this);
  // ADSP 里转发音频消息的程序只在音频进程就绪时转发，否则丢掉消息，也不回答。它从两处得知就绪：音频进程自己报告；
  // 或者向应用处理器查询 avs/audio 在哪个进程里，再跟踪那个进程的状态。Android 由 pd-mapper 回答后一种，这里由我们回答。
  // 没有回答是否就是收不到音频消息的原因，还没有在平板上证实。SLPI 没有这项服务也能工作，所以不告诉它
  if (facts->locator && listen(locatorPort, locate, this)) {
    IOLockLock(networkLock);
    const bool told = qrtr_announce(&network, LOCATOR_SERVICE, LOCATOR_VERSION, locatorPort);
    IOLockUnlock(networkLock);
    LOG("%s: service locator %s", facts->name, told ? "offered" : "NOT offered, trying again later");
  }
  if (!startThread(runWatch, this)) LOG("%s: cannot watch its processes", facts->name);
  return true;
}

// ---- 协处理器里的进程 ----

// 这两个函数由消息线程调用，已经持有 networkLock，所以直接用 qrtr_send
void Link::processMessage(void *self, const struct qrtr_packet *packet) {
  auto *link = static_cast<Link *>(self);
  struct qmi_message m;
  uint8_t answer[PROCESS_MESSAGE];
  if (!qmi_read(packet->data, packet->size, &m)) return;
  if (m.kind == QMI_INDICATION)
    if (const size_t bytes = process_acknowledge(answer, sizeof answer, m.transaction, &m))
      if (!qrtr_send(&link->network, packet->fromNode, packet->fromPort, statePort, answer, bytes)) LOG("%s: change of state NOT acknowledged", link->facts->name);
  const uint32_t state = process_state(&m);
  if (state == PROCESS_UNKNOWN) { if (m.id == PROCESS_WATCH) LOG("%s: %s: state refused: %d", link->facts->name, link->facts->processes[0].name, qmi_result(&m)); return; }
  LOG("%s: %s is %s (%08x)", link->facts->name, link->facts->processes[0].name, process_state_name(state), state);
  const uint32_t before = __atomic_exchange_n(&link->processState, state, __ATOMIC_ACQ_REL);
  if (before == PROCESS_UP && state != PROCESS_UP && link->processLost) link->processLost();
}
void Link::locate(void *self, const struct qrtr_packet *packet) {
  auto *link = static_cast<Link *>(self);
  struct qmi_message m;
  uint8_t answer[LOCATOR_MESSAGE];
  char service[PROCESS_NAME + 1], reason[128];
  if (!qmi_read(packet->data, packet->size, &m)) return;
  process_text(&m, 1, service, sizeof service);
  process_text(&m, 2, reason, sizeof reason);
  const size_t bytes = process_locate(answer, sizeof answer, &m, link->facts->processes, 2);
  const bool sent = bytes && qrtr_send(&link->network, packet->fromNode, packet->fromPort, locatorPort, answer, bytes);
  LOG("%s: port %u asks the locator, message %x: %s %s, %s", link->facts->name, packet->fromPort, m.id, service, reason, sent ? "answered" : "NOT answered");
}
// 询问进程的状态，之后留下来补发没有发出去的问候、宣布和确认
void Link::runWatch(void *self, wait_result_t) {
  auto *link = static_cast<Link *>(self);
  link->watchProcess();
  bool before = true;
  unsigned pause = 1000;
  for (;;) {
    IOLockLock(link->networkLock);
    const bool settled = qrtr_settle(&link->network);
    IOLockUnlock(link->networkLock);
    if (settled != before) LOG("%s: %s", link->facts->name, settled ? "the message network caught up" : "some network messages are NOT sent yet");
    before = settled;
    if (link->failed) return;
    if (settled) { pause = 1000; pauseThread(&link->watchAwake, 60000); }
    else { IOSleep(pause); pause = min(pause * 2, 32000u); }
  }
}
void Link::watchProcess() {
  Link *link = this;
  const char *name = link->facts->processes[0].name;
  struct qrtr_service service = {};
  uint8_t request[PROCESS_MESSAGE];
  for (unsigned i = 0; i < 1000 && !link->findService(PROCESS_SERVICE, &service); i++) IOSleep(10);
  if (!service.service) { LOG("%s: does not report the state of its processes", link->facts->name); return; }
  for (unsigned i = 1; i <= 3 && !__atomic_load_n(&link->processState, __ATOMIC_ACQUIRE); i++) {
    if (!link->sendTo(service, statePort, request, process_watch(request, sizeof request, i, name))) LOG("%s: cannot ask for the state of %s", link->facts->name, name);
    IOSleep(1000);
  }
  if (!__atomic_load_n(&link->processState, __ATOMIC_ACQUIRE)) LOG("%s: %s: no state", link->facts->name, name);
}
unsigned Link::waitProcess(unsigned milliseconds) {
  unsigned waited = 0;
  for (; waited < milliseconds && !failed && __atomic_load_n(&processState, __ATOMIC_ACQUIRE) != PROCESS_UP; waited += 10) IOSleep(10);
  return waited;
}
bool Link::listen(uint32_t number, void (*receive)(void *, const struct qrtr_packet *), void *context) {
  bool added = false;
  IOLockLock(networkLock);
  for (Port &port : ports) if (!port.receive) { port = {number, receive, context}; added = true; break; }
  IOLockUnlock(networkLock);
  return added;
}
bool Link::findService(uint32_t service, struct qrtr_service *found) {
  IOLockLock(networkLock);
  const struct qrtr_service *s = qrtr_find(&network, service);
  if (s) *found = *s;
  IOLockUnlock(networkLock);
  return s != nullptr;
}
bool Link::sendTo(const struct qrtr_service &service, uint32_t port, const uint8_t *data, size_t bytes) {
  IOLockLock(networkLock);
  const int sent = qrtr_send(&network, service.node, service.port, port, data, bytes);
  IOLockUnlock(networkLock);
  return sent;
}
