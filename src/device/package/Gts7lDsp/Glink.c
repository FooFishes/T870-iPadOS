/* SPDX-License-Identifier: MIT */
#include "Glink.h"
#include "DspWords.h"

enum {
  Version = 0, VersionAck = 1, Open = 2, Close = 3, OpenAck = 4, Intent = 5, Done = 6, AskIntent = 7, AskIntentAck = 8, Data = 9,
  CloseAck = 11, DataMore = 12, ReadNotify = 13, DoneReuse = 14, Signals = 15,
  headerBytes = 8, dataHeader = 16, spare = 16, chunkMost = 8192, chunkLeast = 256,
};
static const uint32_t reuseFeature = 1;

/* ---- 环形缓冲区 ---- */

static uint32_t waiting(struct glink *g) {
  const uint32_t head = *g->in.head, tail = *g->in.tail;
  if (head >= g->in.bytes || tail >= g->in.bytes || (head | tail) & 7) { g->broken = GLINK_BAD_POSITION; return 0; }
  dsp_barrier();
  return head >= tail ? head - tail : g->in.bytes - tail + head;
}
/* 从读到的位置之后 offset 处取数据。offset 是 4 的倍数 */
static void peek(const struct glink *g, uint32_t offset, uint8_t *to, uint32_t bytes) {
  uint32_t at = *g->in.tail + offset;
  if (at >= g->in.bytes) at -= g->in.bytes;
  for (uint32_t i = 0; i < bytes; i += 4) {
    const uint32_t word = g->in.words[at / 4];
    for (uint32_t b = 0; b < 4 && i + b < bytes; b++) to[i + b] = (uint8_t)(word >> 8 * b);
    if ((at += 4) == g->in.bytes) at = 0;
  }
}
static void consume(struct glink *g, uint32_t bytes) {
  uint32_t at = *g->in.tail + ((bytes + 7) & ~7u);
  if (at >= g->in.bytes) at -= g->in.bytes;
  dsp_barrier();
  *g->in.tail = at;
  dsp_barrier();
}
/* 还能写多少。总是留出一点，否则写满和全空分不开 */
static uint32_t space(struct glink *g) {
  const uint32_t head = *g->out.head, tail = *g->out.tail;
  if (head >= g->out.bytes || tail >= g->out.bytes || (head | tail) & 7) { g->broken = GLINK_BAD_POSITION; return 0; }
  const uint32_t room = tail > head ? tail - head : g->out.bytes - head + tail;
  return room > spare ? room - spare : 0;
}
static uint32_t put(struct glink *g, uint32_t at, const uint8_t *from, uint32_t bytes) {
  for (uint32_t i = 0; i < bytes; i += 4) {
    uint32_t word = 0;
    for (uint32_t b = 0; b < 4 && i + b < bytes; b++) word |= (uint32_t)from[i + b] << 8 * b;
    g->out.words[at / 4] = word;
    if ((at += 4) == g->out.bytes) at = 0;
  }
  return at;
}
/* header 的长度是 4 的倍数。整体补齐到 8 字节 */
static void append(struct glink *g, const uint8_t *header, uint32_t headerSize, const uint8_t *data, uint32_t bytes) {
  uint32_t at = put(g, *g->out.head, header, headerSize);
  at = put(g, at, data, bytes);
  if (at & 4) { g->out.words[at / 4] = 0; if ((at += 4) == g->out.bytes) at = 0; }
  dsp_barrier();
  *g->out.head = at;
  dsp_barrier();
  g->commandsOut++;
  g->events.kick(g->events.context);
}

/* ---- 命令 ---- */

static void flush(struct glink *g) {
  while (g->queueCount && !g->broken) {
    const uint32_t i = g->queueFirst;
    if (space(g) < g->queue[i].bytes) return;
    append(g, g->queue[i].data, g->queue[i].bytes, NULL, 0);
    g->queueFirst = (i + 1) % GLINK_QUEUE;
    g->queueCount--;
  }
}
/* 命令总能交出去：缓冲区满时先排队，下次处理时再写。extra 的长度补齐到 8 */
static void command(struct glink *g, unsigned id, uint32_t first, uint32_t second, const uint8_t *extra, uint32_t bytes) {
  if (g->broken) return;
  if (g->queueCount == GLINK_QUEUE) { g->broken = GLINK_QUEUE_FULL; return; }
  const uint32_t i = (g->queueFirst + g->queueCount++) % GLINK_QUEUE;
  uint8_t *to = g->queue[i].data;
  dsp_put16(to, id);
  dsp_put16(to + 2, first);
  dsp_put32(to + 4, second);
  for (uint32_t b = headerBytes; b < GLINK_COMMAND; b++) to[b] = b - headerBytes < bytes ? extra[b - headerBytes] : 0;
  g->queue[i].bytes = (headerBytes + bytes + 7) & ~7u;
  flush(g);
}
static void advertise(struct glink *g, int channel, uint32_t id) {
  uint8_t extra[8];
  dsp_put32(extra, g->channels[channel].ours[id - 1].size);
  dsp_put32(extra + 4, id);
  command(g, Intent, (uint32_t)channel + 1, 1, extra, sizeof extra);
}
/* 登记一个接收缓冲区 */
static int offer(struct glink *g, int channel, uint32_t size) {
  struct glink_channel *c = &g->channels[channel];
  if (c->oursCount == GLINK_OUR_INTENTS) return 0;
  uint8_t *data = (uint8_t *)g->events.allocate(g->events.context, size);
  if (!data) return 0;
  c->ours[c->oursCount++] = (struct glink_ours){data, size, 0};
  advertise(g, channel, c->oursCount);
  return 1;
}

/* ---- 通道 ---- */

static int same(const char *a, const char *b) {
  while (*a && *a == *b) { a++; b++; }
  return *a == *b;
}
static int find(struct glink *g, const char *name, int create) {
  uint32_t length = 0;
  while (name[length]) length++;
  if (!length || length >= GLINK_NAME) return -1;
  for (int i = 0; i < GLINK_CHANNELS; i++) if (g->channels[i].used && same(g->channels[i].name, name)) return i;
  for (int i = 0; create && i < GLINK_CHANNELS; i++) {
    struct glink_channel *c = &g->channels[i];
    if (c->used) continue;
    c->used = 1;
    for (uint32_t b = 0; b <= length; b++) c->name[b] = name[b];
    return i;
  }
  return -1;
}
static struct glink_channel *ours(struct glink *g, uint32_t id) {
  return id && id <= GLINK_CHANNELS && g->channels[id - 1].used ? &g->channels[id - 1] : NULL;
}
static int theirs(struct glink *g, uint32_t id) {
  for (int i = 0; i < GLINK_CHANNELS; i++) if (g->channels[i].used && g->channels[i].offered && g->channels[i].theirId == id) return i;
  return -1;
}
int glink_ready(const struct glink *g, int channel) {
  if (channel < 0 || channel >= GLINK_CHANNELS) return 0;
  const struct glink_channel *c = &g->channels[channel];
  return c->used && c->offered && c->answered && c->accepted && !g->broken;
}
/* 双方都打开并应答之后，才登记接收缓冲区 */
static void proceed(struct glink *g, int channel) {
  struct glink_channel *c = &g->channels[channel];
  if (!g->connected || !c->wanted) return;
  if (c->offered && !c->answered) { c->answered = 1; command(g, OpenAck, c->theirId, 0, NULL, 0); }
  if (!c->opened) {
    uint32_t length = 0;
    while (c->name[length++]) {}
    c->opened = 1;
    command(g, Open, (uint32_t)channel + 1, length, (const uint8_t *)c->name, length);
  }
  if (!glink_ready(g, channel) || c->advertised) return;
  c->advertised = 1;
  /* 通道关闭后再打开时，缓冲区已经有了 */
  if (c->oursCount) { for (uint32_t i = 0; i < c->oursCount; i++) { c->ours[i].have = 0; advertise(g, channel, i + 1); } return; }
  for (unsigned i = 0; i < 4; i++)
    for (uint32_t n = 0; n < c->need[i].count; n++) if (!offer(g, channel, c->need[i].size)) { g->broken = GLINK_NO_MEMORY; return; }
}
int glink_open(struct glink *g, const char *name, const struct glink_need *need, unsigned groups) {
  const int channel = find(g, name, 1);
  if (channel < 0 || groups > 4 || g->channels[channel].wanted) return -1;
  struct glink_channel *c = &g->channels[channel];
  for (unsigned i = 0; i < groups; i++) c->need[i] = need[i];
  c->wanted = 1;
  proceed(g, channel);
  return channel;
}
/* 对方关闭了通道。它再次打开时重新开始 */
static void closed(struct glink *g, int channel) {
  struct glink_channel *c = &g->channels[channel];
  command(g, CloseAck, c->theirId, 0, NULL, 0);
  c->offered = c->answered = c->opened = c->accepted = c->advertised = c->asked = c->refused = 0;
  c->theirsCount = 0;
}

/* ---- 接收 ---- */

static void receiveData(struct glink *g, uint32_t id, uint32_t intent, uint32_t chunk, uint32_t left) {
  const int channel = theirs(g, id);
  struct glink_channel *c = channel < 0 ? NULL : &g->channels[channel];
  if (!c || !intent || intent > c->oursCount) { g->dropped++; g->last = Data; return; }
  struct glink_ours *to = &c->ours[intent - 1];
  if (chunk > to->size - to->have || left > to->size - to->have - chunk) { g->broken = GLINK_BAD_LENGTH; return; }
  peek(g, dataHeader, to->data + to->have, chunk);
  to->have += chunk;
  if (left) return;
  const uint32_t size = to->have;
  to->have = 0;
  c->received++;
  g->events.receive(g->events.context, channel, to->data, size);
  const int reuse = g->features & reuseFeature;
  command(g, reuse ? DoneReuse : Done, (uint32_t)channel + 1, intent, NULL, 0);
  if (!reuse) advertise(g, channel, intent);
}
static void learnIntent(struct glink *g, uint32_t id, uint32_t size, uint32_t intent) {
  const int channel = theirs(g, id);
  if (channel < 0 || g->channels[channel].theirsCount == GLINK_THEIR_INTENTS) { g->dropped++; g->last = Intent; return; }
  struct glink_channel *c = &g->channels[channel];
  c->theirs[c->theirsCount++] = (struct glink_theirs){intent, size};
  c->asked = 0;
}
/* 对方处理完了一条消息。长度的最高位表示这个缓冲区正在使用，reuse 表示它可以再用一次 */
static void intentDone(struct glink *g, uint32_t id, uint32_t intent, int reuse) {
  const int channel = theirs(g, id);
  if (channel < 0) { g->dropped++; g->last = Done; return; }
  struct glink_channel *c = &g->channels[channel];
  for (uint32_t i = 0; i < c->theirsCount; i++) {
    if (c->theirs[i].id != intent || !(c->theirs[i].size >> 31)) continue;
    if (reuse) c->theirs[i].size &= 0x7fffffff; else c->theirs[i] = c->theirs[--c->theirsCount];
    c->returned++;
    return;
  }
}

/* 处理一条命令，返回它的长度，不完整时返回 0 */
static uint32_t step(struct glink *g, uint32_t available) {
  uint8_t head[dataHeader] = {0};
  peek(g, 0, head, headerBytes);
  const uint32_t id = dsp_get16(head), first = dsp_get16(head + 2), second = dsp_get32(head + 4);
  struct glink_channel *c;
  int channel;
  switch (id) {
    case Version:
      if (first) { g->features &= second; g->connected = 1; }
      command(g, VersionAck, first ? 1 : 0, g->features, NULL, 0);
      for (int i = 0; i < GLINK_CHANNELS; i++) if (g->channels[i].used) proceed(g, i);
      return headerBytes;
    case VersionAck:
      if (first) { g->features &= second; g->connected = 1; }
      for (int i = 0; i < GLINK_CHANNELS; i++) if (g->channels[i].used) proceed(g, i);
      return headerBytes;
    case Open: {
      const uint32_t bytes = headerBytes + ((second + 7) & ~7u);
      char name[GLINK_NAME] = {0};
      if (second > 4096) { g->broken = GLINK_BAD_LENGTH; return 0; }
      if (bytes > available) return 0;
      peek(g, headerBytes, (uint8_t *)name, second < GLINK_NAME - 1 ? second : GLINK_NAME - 1);
      channel = second <= GLINK_NAME ? find(g, name, 1) : -1;
      if (channel < 0) { g->dropped++; g->last = Open; return bytes; }
      c = &g->channels[channel];
      c->theirId = (uint16_t)first;
      c->offered = 1;
      c->answered = 0;
      g->events.offered(g->events.context, c->name);
      proceed(g, channel);
      return bytes;
    }
    case OpenAck:
      if ((c = ours(g, first)) && c->opened) { c->accepted = 1; proceed(g, (int)first - 1); }
      return headerBytes;
    case Close:
      if ((channel = theirs(g, first)) >= 0) closed(g, channel);
      return headerBytes;
    case CloseAck:
    case Signals:
      return headerBytes;
    case Intent: {
      if (second > 1024) { g->broken = GLINK_BAD_LENGTH; return 0; }
      const uint32_t bytes = headerBytes + 8 * second;
      if (bytes > available) return 0;
      for (uint32_t i = 0; i < second; i++) {
        peek(g, headerBytes + 8 * i, head, 8);
        learnIntent(g, first, dsp_get32(head) & 0x7fffffff, dsp_get32(head + 4));
      }
      return bytes;
    }
    case Done:
    case DoneReuse:
      intentDone(g, first, second, id == DoneReuse);
      return headerBytes;
    case AskIntent:
      channel = theirs(g, first);
      if (channel >= 0) {
        const int ok = second && second <= 1 << 20 && offer(g, channel, second);
        command(g, AskIntentAck, (uint32_t)channel + 1, (uint32_t)ok, NULL, 0);
      }
      return headerBytes;
    case AskIntentAck:
      if ((channel = theirs(g, first)) >= 0 && !second) { g->channels[channel].asked = 0; g->channels[channel].refused = 1; }
      return headerBytes;
    case Data:
    case DataMore: {
      if (available < dataHeader) return 0;
      peek(g, 0, head, dataHeader);
      const uint32_t chunk = dsp_get32(head + 8), left = dsp_get32(head + 12), bytes = dataHeader + ((chunk + 7) & ~7u);
      if (chunk >= g->in.bytes) { g->broken = GLINK_BAD_LENGTH; return 0; }
      if (bytes > available) return 0;
      receiveData(g, first, second, chunk, left);
      return bytes;
    }
    case ReadNotify:
      g->askedToTell = 1;
      return headerBytes;
    default:
      g->dropped++;
      g->last = id;
      return headerBytes;
  }
}

void glink_begin(struct glink *g) {
  g->features = reuseFeature;
  command(g, Version, 1, g->features, NULL, 0);
}
unsigned glink_poll(struct glink *g) {
  unsigned count = 0;
  flush(g);
  while (!g->broken) {
    const uint32_t available = waiting(g);
    if (available < headerBytes) break;
    const uint32_t bytes = step(g, available);
    if (!bytes || g->broken) break;
    consume(g, bytes);
    g->commandsIn++;
    count++;
  }
  if (g->askedToTell) { g->askedToTell = 0; g->events.kick(g->events.context); }   /* 对方在等空位 */
  return count;
}

/* ---- 发送 ---- */

int glink_room(struct glink *g, int channel, uint32_t size) {
  if (!glink_ready(g, channel) || g->queueCount || space(g) < dataHeader + size + 8) return 0;
  const struct glink_channel *c = &g->channels[channel];
  for (uint32_t i = 0; i < c->theirsCount; i++) if (!(c->theirs[i].size >> 31) && c->theirs[i].size >= size) return 1;
  return 0;
}
int glink_send_some(struct glink *g, int channel, struct glink_send *s) {
  if (!glink_ready(g, channel) || !s->size) return -1;
  struct glink_channel *c = &g->channels[channel];
  if (!s->started) {
    /* 选够大的里面最小的 */
    struct glink_theirs *best = NULL;
    for (uint32_t i = 0; i < c->theirsCount; i++)
      if (!(c->theirs[i].size >> 31) && c->theirs[i].size >= s->size && (!best || c->theirs[i].size < best->size)) best = &c->theirs[i];
    if (!best) {
      if (c->refused) { c->refused = 0; return -1; }
      if (!c->asked) { c->asked = 1; command(g, AskIntent, (uint32_t)channel + 1, s->size, NULL, 0); }
      return g->broken ? -1 : 0;
    }
    best->size |= 1u << 31;
    s->intent = best->id;
    s->started = 1;
  }
  while (s->sent < s->size) {
    flush(g);
    const uint32_t room = g->queueCount ? 0 : space(g), left = s->size - s->sent;
    if (g->broken) return -1;
    if (room < dataHeader + (left < chunkLeast ? (left + 7) & ~7u : chunkLeast)) return 0;
    uint32_t chunk = left < chunkMost ? left : chunkMost;
    if (chunk > room - dataHeader) chunk = (room - dataHeader) & ~7u;
    uint8_t header[dataHeader];
    dsp_put16(header, s->sent ? DataMore : Data);
    dsp_put16(header + 2, (uint32_t)channel + 1);
    dsp_put32(header + 4, s->intent);
    dsp_put32(header + 8, chunk);
    dsp_put32(header + 12, left - chunk);
    append(g, header, dataHeader, s->data + s->sent, chunk);
    s->sent += chunk;
  }
  c->sent++;
  return 1;
}
