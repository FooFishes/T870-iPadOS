// SPDX-License-Identifier: MIT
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
}

// ---- 状态位 ----

void Link::interrupted(unsigned signal) {
  __atomic_fetch_or(&pending, 1u << (signal & 31), __ATOMIC_RELEASE);
  wakeThread(&linkAwake);
}
bool Link::running(uint32_t *state) {
  if (!stateIn) stateIn = sharedItem(facts->host, facts->stateIn, SMP2P_BYTES, false, nullptr);
  *state = 0;
  return stateIn && smp2p_read(stateIn, "slave-kernel", state) && *state & SMP2P_READY && !(*state & SMP2P_FATAL);
}
bool Link::openStates() {
  uint32_t state;
  if (stateOut) return true;
  volatile uint32_t *item = sharedItem(facts->host, facts->stateOut, SMP2P_BYTES, true, nullptr);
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
}
// 没有就绪时，看它在公共内存里建了什么，可以知道启动走到了哪里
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
  if (stateIn) LOG("%s: its state block: %08x %08x %08x %08x %08x", facts->name, stateIn[0], stateIn[1], stateIn[2], stateIn[3], stateIn[4]);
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
  for (unsigned i = 0; i < milliseconds; i += 10) {
    if (running(&state)) break;
    if (state & SMP2P_FATAL) break;
    if (i == 500) logItems();
    IOSleep(10);
  }
  checkState();
  if (!(state & SMP2P_READY) || state & SMP2P_FATAL) { LOG("%s: not ready after %u ms, state %x", facts->name, milliseconds, state); logCrash(); logItems(); return false; }
  // 处理器自己提出供电请求之后，我们的就可以撤销
  for (unsigned i = 0; i < 2000 && !(state & SMP2P_HANDOVER); i += 10) { IOSleep(10); running(&state); }
  checkState();
  if (state & SMP2P_HANDOVER && !powerReleased) { powerReleased = true; releasePower(*facts); }
  return true;
}

// ---- GLINK ----

// 收到的消息在这里复制一份，由另一个线程交给主人。运行时已经持有 lock
static void received(void *context, int channel, const uint8_t *data, size_t size) {
  auto *link = static_cast<Link *>(context);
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
  network.send = [](void *context, const uint8_t *message, size_t bytes) { dsp_send(static_cast<Link *>(context)->networkChannel, message, bytes); };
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
  if (networkChannel) { network.remote = facts->node; qrtr_hello(&network); }
  IOLockUnlock(networkLock);
  return networkChannel != nullptr;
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
