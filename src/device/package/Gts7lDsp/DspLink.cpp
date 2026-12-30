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

// ---- 排队，交给主人 ----

static uint32_t milliseconds(uint64_t absolute) {
  uint64_t ns;
  absolutetime_to_nanoseconds(absolute, &ns);
  return static_cast<uint32_t>(ns / NSEC_PER_MSEC);
}
namespace {
struct Item { struct message m; Lane::Deliver deliver; void *to; };     // 内容紧跟在后面
Item *newItem(enum message_kind kind, unsigned source, const void *head, size_t headBytes, const void *data, size_t bytes) {
  const size_t all = sizeof(Item) + headBytes + bytes;
  auto *item = static_cast<Item *>(IOMallocData(all));
  if (!item) { LOG("no memory for a message"); return nullptr; }
  *item = {};
  item->m.arrived = mach_absolute_time();
  item->m.bytes = static_cast<uint32_t>(all);
  item->m.kind = static_cast<uint8_t>(kind);
  item->m.source = static_cast<uint8_t>(source);
  auto *content = reinterpret_cast<uint8_t *>(item + 1);
  memcpy(content, head, headBytes);
  if (bytes) memcpy(content + headBytes, data, bytes);
  return item;
}
void discard(struct message *m) {
  while (m) {
    struct message *next = m->next;
    IOFreeData(m, m->bytes);
    m = next;
  }
}
}  // namespace

bool Lane::start(const char *title) {
  if (__atomic_load_n(&name, __ATOMIC_RELAXED)) return true;
  if (!lock && !(lock = IOLockAlloc())) return false;
  if (!startThread(run, this)) return false;               // 锁留着，下次再试
  __atomic_store_n(&name, title, __ATOMIC_RELEASE);        // 有了名字才算启动，别的线程也才会来看这条队
  return true;
}
void Lane::put(enum message_kind kind, unsigned source, Deliver deliver, void *to, const void *head, size_t headBytes, const void *data, size_t bytes) {
  Item *item = newItem(kind, source, head, headBytes, data, bytes);
  if (!item) { __atomic_fetch_add(&unstored, 1, __ATOMIC_RELAXED); return; }
  item->deliver = deliver;
  item->to = to;
  IOLockLock(lock);
  struct message *gone = message_put(&queue, &item->m);
  IOLockUnlock(lock);
  discard(gone);
  wakeThread(&awake);
}
void Lane::run(void *self, wait_result_t) {
  auto *lane = static_cast<Lane *>(self);
  for (;;) {
    const uint64_t now = mach_absolute_time();
    IOLockLock(lane->lock);
    if (lane->busy) lane->slowest = max(lane->slowest, now - lane->busy);
    struct message *m = message_take(&lane->queue, now);
    lane->busy = m ? now : 0;
    IOLockUnlock(lane->lock);
    if (!m) { pauseThread(&lane->awake, 60000); continue; }
    auto *item = reinterpret_cast<Item *>(m);
    item->deliver(item->to, reinterpret_cast<uint8_t *>(item + 1), m->bytes - sizeof(Item), {m->arrived, m->missed});
    discard(m);
  }
}

static void toChannel(void *to, uint8_t *content, size_t bytes, const Delivery &) {
  const auto *channel = static_cast<const DspChannel *>(to);
  channel->receive(channel->context, content, bytes);
}
static void toPort(void *to, uint8_t *content, size_t, const Delivery &d) {
  const auto *port = static_cast<const Link::Port *>(to);
  auto *packet = reinterpret_cast<struct qrtr_packet *>(content);
  packet->data = content + sizeof *packet;
  port->receive(port->context, packet, d);
}
// 收到一条完整的消息。运行时已经持有 lock
void Link::received(void *self, int number, const uint8_t *data, size_t size) {
  auto *link = static_cast<Link *>(self);
  DspChannel &channel = link->channels[number];
  if (!channel.link) return;                       // 不是我们打开的
  if (channel.lane) {
    if (link->glink->channels[number].received <= 4) link->logMessage("received", number, data, size);
    channel.lane->put(MESSAGE_CONTROL, 0, toChannel, &channel, data, size, nullptr, 0);
    return;
  }
  IOLockLock(link->networkLock);
  qrtr_handle(&link->network, data, size);
  IOLockUnlock(link->networkLock);
}

// ---- 各条队的情况 ----

Traffic Link::traffic() {
  Traffic t = {};
  uint64_t oldest = 0, waited = 0, slowest = 0;
  for (Lane &lane : lanes) {
    if (!__atomic_load_n(&lane.name, __ATOMIC_ACQUIRE)) continue;
    IOLockLock(lane.lock);
    const uint64_t now = mach_absolute_time(), current = lane.busy ? now - lane.busy : 0, slow = max(lane.slowest, current);
    const struct message_queue &q = lane.queue;
    t.bytes += q.bytes; t.count += q.count; t.lost += q.lost + __atomic_load_n(&lane.unstored, __ATOMIC_RELAXED); t.merged += q.merged;
    t.most = max(t.most, q.most);
    oldest = max(oldest, message_oldest(&q, now));
    waited = max(waited, q.longest);
    if (!t.where || slow > slowest) { slowest = slow; t.where = lane.name; }
    IOLockUnlock(lane.lock);
  }
  t.oldest = milliseconds(oldest); t.waited = max(milliseconds(waited), t.oldest); t.slowest = milliseconds(slowest);
  return t;
}
void Link::logTraffic(const Traffic &t) {
  IOLockLock(lock);
  const uint32_t in = glink->commandsIn, out = glink->commandsOut, waiting = glink->queueCount;
  IOLockUnlock(lock);
  LOG("%s: traffic: %u interrupts, %u commands in, %u out, %u waiting; out %x/%x, in %x/%x; queued %u messages, %u bytes, oldest %u ms; most %u bytes, longest wait %u ms, slowest owner %u ms (%s); "
      "%u lost, %u replaced by newer ones", facts->name, __atomic_load_n(&interrupts, __ATOMIC_RELAXED), in, out, waiting, *glink->out.head, *glink->out.tail, *glink->in.head,
      *glink->in.tail, t.count, t.bytes, t.oldest, t.most, t.waited, t.slowest, t.where, t.lost, t.merged);
}
void Link::logChannels() {
  for (int i = 0; i < GLINK_CHANNELS; i++) {
    IOLockLock(lock);
    const struct glink_channel &c = glink->channels[i];
    const uint32_t wanted = c.wanted, sent = c.sent, returned = c.returned, got = c.received, theirs = c.theirsCount, ours = c.oursCount;
    unsigned busy = 0;
    for (uint32_t k = 0; k < theirs; k++) busy += c.theirs[k].size >> 31;
    IOLockUnlock(lock);
    if (wanted) LOG("%s: traffic: %s: sent %u, handled %u, received %u; their buffers %u, %u in use; ours %u", facts->name, c.name, sent, returned, got, theirs, busy, ours);
  }
}
// 每秒看一次。测试时每 5 秒写一次，连同各个通道，用来区分“没有发出”“对方没有处理”“对方没有回答”，最多 24 次；
// 平时第 1、2、4、8……分钟各写一行，另外丢了样本、主人慢得出奇时也写，再翻一倍才再写一次
void Link::report() {
  const uint64_t now = mach_absolute_time();
  if (now < lookNext) return;
  clock_interval_to_deadline(1, kSecondScale, &lookNext);
  const Traffic t = traffic();
  const bool trouble = t.slowest >= max(200u, shownSlowest * 2) || t.lost > shownLost * 2;
  if (!reportNext) clock_interval_to_deadline(verbose ? 5 : 60, kSecondScale, &reportNext);
  const bool due = now >= reportNext;
  if (due && verbose) clock_interval_to_deadline(5, kSecondScale, &reportNext);
  else if (due) { reportPause = reportPause ? reportPause * 2 : now - began; reportNext = now + reportPause; }
  IOLockLock(lock);
  const uint32_t commands = glink->commandsIn + glink->commandsOut;
  IOLockUnlock(lock);
  const bool detailed = due && verbose && reports < 24 && commands != shownCommands;
  if (!trouble && !detailed && !(due && !verbose)) return;
  if (trouble) { shownSlowest = t.slowest; shownLost = t.lost; }
  logTraffic(t);
  if (!detailed) return;
  shownCommands = commands;
  reports++;
  logChannels();
}
// 不能丢的消息积压太多：主人停住了。先不取对方的消息，它的缓冲区满了会自己停下来，好过丢掉或者用光内存
bool Link::crowded() {
  bool much = false;
  for (Lane &lane : lanes) {
    if (!__atomic_load_n(&lane.name, __ATOMIC_ACQUIRE)) continue;
    IOLockLock(lane.lock);
    much |= lane.queue.bytes - lane.queue.loose > 256u << 10;
    IOLockUnlock(lane.lock);
  }
  return much;
}

void Link::runLink(void *self, wait_result_t) {
  auto *link = static_cast<Link *>(self);
  bool told = false;
  for (;;) {
    // 有中断时很快处理；中断不来时每 20 毫秒也看一次
    pauseThread(&link->linkAwake, 20);
    __atomic_exchange_n(&link->pending, 0, __ATOMIC_ACQ_REL);
    link->checkState();
    link->report();
    if (link->failed || link->crowded()) continue;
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
  if (!networkLock) networkLock = IOLockAlloc();
  if (!g || !lock || !networkLock || !lanes[control].start("control") || !lanes[events].start("events")) return false;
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
  began = mach_absolute_time();
  if (!startThread(runLink, this)) return false;
  for (unsigned i = 0; i < 2000 && !__atomic_load_n(&glink->connected, __ATOMIC_ACQUIRE); i += 5) IOSleep(5);
  LOG("%s: link %s, features %x", facts->name, glink->connected ? "is up" : "does not answer", glink->features);
  return glink->connected;
}

DspChannel *Link::open(const char *name, const struct glink_need *need, unsigned groups, DspReceive receive, void *context, bool own) {
  if (!glink || failed) return nullptr;
  // 打开以后马上会有消息，所以先准备好队
  unsigned which = own ? events : control;         // 自己的队用完时和读数共用，那里允许慢
  for (unsigned i = firstOwn; own && i < laneCount; i++) {
    if (__atomic_exchange_n(&taken[i], true, __ATOMIC_ACQ_REL)) continue;
    which = i;
    if (!lanes[i].start(name)) return nullptr;
    break;
  }
  IOLock *sending = IOLockAlloc();
  if (!sending) return nullptr;
  IOLockLock(lock);
  const int number = glink_open(glink, name, need, groups);
  if (number >= 0) channels[number] = {this, number, receive, context, receive ? &lanes[which] : nullptr, sending, false, 0};
  bool ready = number >= 0 && glink_ready(glink, number);
  IOLockUnlock(lock);
  if (number < 0) { __atomic_store_n(&taken[which], false, __ATOMIC_RELEASE); IOLockFree(sending); LOG("%s: cannot open %s", facts->name, name); return nullptr; }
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
  // 一直发不出去时，第 1、2、4、8……次才写
  if (result <= 0) {
    if (send.sent) __atomic_store_n(&channel->broken, true, __ATOMIC_RELAXED);
    const uint32_t times = ++channel->unsent;
    if (!(times & (times - 1))) LOG("%s: %zu bytes for channel %d not sent, %u written, %u failures in a row", link->facts->name, size, channel->number, send.sent, times);
  } else if (channel->unsent) {
    LOG("%s: channel %d sends again after %u failures", link->facts->name, channel->number, channel->unsent);
    channel->unsent = 0;
  }
  IOLockUnlock(channel->sending);
  return result > 0;
}

// ---- 消息网络 ----

// 这几个函数由 network 调用，都持有 networkLock，所以只排队
constexpr uint32_t outgoingMost = 8 << 10;       // 问候、确认和回答都很短，积到这么多就是发不出去，先记在 network 里
static int queueSend(void *context, const uint8_t *message, size_t bytes) {
  auto *link = static_cast<Link *>(context);
  if (link->outgoing.bytes > outgoingMost) return 0;
  Item *item = newItem(MESSAGE_CONTROL, 0, message, bytes, nullptr, 0);
  if (!item) return 0;
  message_put(&link->outgoing, &item->m);
  wakeThread(&link->sendAwake);
  return 1;
}
static void queueData(void *context, const struct qrtr_packet *packet) {
  auto *link = static_cast<Link *>(context);
  for (unsigned i = 0; i < MESSAGE_SOURCES; i++) {
    Link::Port &port = link->ports[i];
    if (!port.receive || port.number != packet->toPort) continue;
    const enum message_kind kind = port.sort ? port.sort(port.context, packet, mach_absolute_time()) : MESSAGE_CONTROL;
    link->lanes[kind == MESSAGE_CONTROL ? Link::control : Link::events].put(kind, i, toPort, &port, packet, sizeof *packet, packet->data, packet->size);
  }
}
static void queueChange(void *context, const struct qrtr_service *service, int present) {
  auto *link = static_cast<Link *>(context);
  const uint32_t here = present != 0;
  link->lanes[Link::control].put(MESSAGE_CONTROL, 0, [](void *to, uint8_t *content, size_t, const Delivery &) {
    const auto *s = reinterpret_cast<const struct qrtr_service *>(content);
    LOG("%s: service %u version %u instance %u at %u:%u %s", static_cast<Link *>(to)->facts->name, s->service, s->instance & 0xff, s->instance >> 8, s->node, s->port,
        dsp_get32(content + sizeof *s) ? "appeared" : "is gone");
  }, link, service, sizeof *service, &here, sizeof here);
}

bool Link::openNetwork() {
  if (networkChannel) return true;
  static const struct glink_need need[] = {{0x800, 5}, {0x2000, 3}, {0x4400, 2}};   // 设备树的 qcom,intents
  // 打开通道后马上会有消息，所以先准备好
  network.context = this;
  network.remote = facts->node;
  network.send = queueSend;
  network.receive = queueData;
  network.changed = queueChange;
  if (!(networkChannel = open("IPCRTR", need, 3, nullptr, nullptr))) return false;
  if (!startThread(runSender, this)) return false;
  IOLockLock(networkLock);
  if (!network.greeted) qrtr_hello(&network);      // 对方先问候时已经回过了
  IOLockUnlock(networkLock);
  listen(statePort, nullptr, processMessage, this);
  // ADSP 里转发音频消息的程序只在音频进程就绪时转发，否则丢掉消息，也不回答。它从两处得知就绪：音频进程自己报告；
  // 或者向应用处理器查询 avs/audio 在哪个进程里，再跟踪那个进程的状态。Android 由 pd-mapper 回答后一种，这里由我们回答。
  // 没有回答是否就是收不到音频消息的原因，还没有在平板上证实。SLPI 没有这项服务也能工作，所以不告诉它
  if (facts->locator && listen(locatorPort, nullptr, locate, this)) {
    IOLockLock(networkLock);
    qrtr_announce(&network, LOCATOR_SERVICE, LOCATOR_VERSION, locatorPort);
    IOLockUnlock(networkLock);
    LOG("%s: service locator offered", facts->name);
  }
  if (!startThread(runWatch, this)) LOG("%s: cannot watch its processes", facts->name);
  return true;
}

// 发出 outgoing 里的消息。一条发不出去就隔一会儿再发同一条：少一个问候或者确认，对方就不再发数据
void Link::runSender(void *self, wait_result_t) {
  auto *link = static_cast<Link *>(self);
  for (;;) {
    IOLockLock(link->networkLock);
    qrtr_settle(&link->network);                   // 队曾经满过时，还有没排进来的
    struct message *m = message_take(&link->outgoing, mach_absolute_time());
    IOLockUnlock(link->networkLock);
    if (!m) { pauseThread(&link->sendAwake, 60000); continue; }
    const auto *item = reinterpret_cast<const Item *>(m);
    unsigned pause = 1000, tries = 1;
    for (; !dsp_send(link->networkChannel, item + 1, m->bytes - sizeof(Item)); tries++) {
      if (tries == 1) LOG("%s: some network messages are NOT sent yet", link->facts->name);
      if (link->failed || __atomic_load_n(&link->networkChannel->broken, __ATOMIC_RELAXED)) { LOG("%s: the message network cannot send any more", link->facts->name); discard(m); return; }
      IOSleep(pause);
      pause = min(pause * 2, 32000u);
    }
    __atomic_store_n(&link->introduced, true, __ATOMIC_RELEASE);
    if (tries > 1) LOG("%s: the message network caught up after %u tries", link->facts->name, tries);
    discard(m);
  }
}

// ---- 协处理器里的进程 ----

// 回答一条消息。在 control 队的线程里调用，所以只排队，不等它发出去
bool Link::reply(const struct qrtr_packet *packet, uint32_t fromPort, const uint8_t *data, size_t bytes) {
  IOLockLock(networkLock);
  const int queued = qrtr_send(&network, packet->fromNode, packet->fromPort, fromPort, data, bytes);
  IOLockUnlock(networkLock);
  return queued;
}
void Link::processMessage(void *self, const struct qrtr_packet *packet, const Delivery &) {
  auto *link = static_cast<Link *>(self);
  struct qmi_message m;
  uint8_t answer[PROCESS_MESSAGE];
  if (!qmi_read(packet->data, packet->size, &m)) return;
  if (m.kind == QMI_INDICATION)
    if (const size_t bytes = process_acknowledge(answer, sizeof answer, m.transaction, &m))
      if (!link->reply(packet, statePort, answer, bytes)) LOG("%s: change of state NOT acknowledged", link->facts->name);
  const uint32_t state = process_state(&m);
  if (state == PROCESS_UNKNOWN) { if (m.id == PROCESS_WATCH) LOG("%s: %s: state refused: %d", link->facts->name, link->facts->processes[0].name, qmi_result(&m)); return; }
  LOG("%s: %s is %s (%08x)", link->facts->name, link->facts->processes[0].name, process_state_name(state), state);
  const uint32_t before = __atomic_exchange_n(&link->processState, state, __ATOMIC_ACQ_REL);
  if (before == PROCESS_UP && state != PROCESS_UP && link->processLost) link->processLost();
}
void Link::locate(void *self, const struct qrtr_packet *packet, const Delivery &) {
  auto *link = static_cast<Link *>(self);
  struct qmi_message m;
  uint8_t answer[LOCATOR_MESSAGE];
  char service[PROCESS_NAME + 1], reason[128];
  if (!qmi_read(packet->data, packet->size, &m)) return;
  process_text(&m, 1, service, sizeof service);
  process_text(&m, 2, reason, sizeof reason);
  const size_t bytes = process_locate(answer, sizeof answer, &m, link->facts->processes, 2);
  const bool sent = bytes && link->reply(packet, locatorPort, answer, bytes);
  LOG("%s: port %u asks the locator, message %x: %s %s, %s", link->facts->name, packet->fromPort, m.id, service, reason, sent ? "answered" : "NOT answered");
}
// 询问进程的状态，问到以后就结束，之后的变化由它自己报告
void Link::runWatch(void *self, wait_result_t) { static_cast<Link *>(self)->watchProcess(); }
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
bool Link::listen(uint32_t number, Sort sort, Receive receive, void *context) {
  bool added = false;
  IOLockLock(networkLock);
  for (Port &port : ports) if (!port.receive) { port = {number, sort, receive, context}; added = true; break; }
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
bool Link::canSend(size_t bytes) {
  if (failed || !__atomic_load_n(&introduced, __ATOMIC_ACQUIRE) || __atomic_load_n(&networkChannel->broken, __ATOMIC_RELAXED)) return false;
  IOLockLock(lock);
  const int room = glink_room(glink, networkChannel->number, static_cast<uint32_t>(QRTR_HEADER + bytes));
  IOLockUnlock(lock);
  return room;
}
bool Link::sendTo(const struct qrtr_service &service, uint32_t port, const uint8_t *data, size_t bytes) {
  if (!__atomic_load_n(&introduced, __ATOMIC_ACQUIRE)) return false;       // 还在 outgoing 里
  uint8_t message[QRTR_HEADER + QRTR_DATA_MOST];
  IOLockLock(networkLock);
  const size_t length = qrtr_data(&network, message, sizeof message, service.node, service.port, port, data, bytes);
  IOLockUnlock(networkLock);
  return length && dsp_send(networkChannel, message, length);
}
