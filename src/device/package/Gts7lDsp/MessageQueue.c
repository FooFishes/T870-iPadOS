/* SPDX-License-Identifier: MIT */
#include "MessageQueue.h"

static void append(struct message_chain *c, struct message *m) {
  m->next = NULL;
  if (c->last) c->last->next = m; else c->first = m;
  c->last = m;
}
static void leave(struct message_queue *q, const struct message *m) {
  q->count--;
  q->bytes -= m->bytes;
  if (m->kind == MESSAGE_ORDERED) q->loose -= m->bytes;
}

/* 丢掉最老的样本，直到放得下 bytes。返回丢掉的 */
static struct message *evict(struct message_queue *q, uint32_t bytes) {
  struct message *gone = NULL, *before = NULL;
  for (struct message *m = q->others.first, *next; m && q->loose + bytes > MESSAGE_LIMIT; m = next) {
    next = m->next;
    if (m->kind != MESSAGE_ORDERED) { before = m; continue; }
    if (before) before->next = next; else q->others.first = next;
    if (q->others.last == m) q->others.last = before;
    leave(q, m);
    q->lost++;
    q->gaps[m->source]++;
    m->next = gone;
    gone = m;
  }
  return gone;
}
/* 新的站在旧的位置上，不用重新排队 */
static struct message *replace(struct message_queue *q, struct message *m) {
  for (struct message *old = q->others.first, *before = NULL; old; before = old, old = old->next) {
    if (old->kind != MESSAGE_LATEST || old->source != m->source) continue;
    m->next = old->next;
    if (before) before->next = m; else q->others.first = m;
    if (q->others.last == old) q->others.last = m;
    leave(q, old);
    q->merged++;
    old->next = NULL;
    return old;
  }
  append(&q->others, m);
  return NULL;
}

struct message *message_put(struct message_queue *q, struct message *m) {
  struct message *gone = NULL;
  if (m->kind == MESSAGE_CONTROL) append(&q->control, m);
  else if (m->kind == MESSAGE_LATEST) gone = replace(q, m);
  else {
    if (m->kind == MESSAGE_ORDERED) gone = evict(q, m->bytes);
    append(&q->others, m);
  }
  q->count++;
  q->bytes += m->bytes;
  if (m->kind == MESSAGE_ORDERED) q->loose += m->bytes;
  if (q->bytes > q->most) q->most = q->bytes;
  return gone;
}

struct message *message_take(struct message_queue *q, uint64_t now) {
  struct message_chain *c = q->control.first ? &q->control : &q->others;
  struct message *m = c->first;
  if (!m) return NULL;
  c->first = m->next;
  if (!c->first) c->last = NULL;
  m->next = NULL;
  leave(q, m);
  m->missed = m->kind == MESSAGE_CONTROL ? 0 : q->gaps[m->source];
  if (m->missed) q->gaps[m->source] = 0;
  if (now > m->arrived && now - m->arrived > q->longest) q->longest = now - m->arrived;
  return m;
}

uint64_t message_oldest(const struct message_queue *q, uint64_t now) {
  uint64_t oldest = now;
  for (const struct message *m = q->control.first; m; m = m->next) if (m->arrived < oldest) oldest = m->arrived;
  for (const struct message *m = q->others.first; m; m = m->next) if (m->arrived < oldest) oldest = m->arrived;
  return now - oldest;
}
