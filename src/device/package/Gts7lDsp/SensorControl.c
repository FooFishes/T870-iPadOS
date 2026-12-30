/* SPDX-License-Identifier: MIT */
#include "SensorControl.h"

static void failed(struct sensor_control *c, uint64_t now) {
  uint64_t pause = SENSOR_RETRY_FIRST;
  for (uint32_t i = 0; i < c->failures && pause < SENSOR_RETRY_LAST; i++) pause *= 2;
  c->failures++;
  c->retry = now + pause;
  c->waiting = 0;
  c->doubtful = 1;
}
static uint64_t since(uint64_t now, uint64_t then) { return now > then ? now - then : 0; }

int sensor_control_due(struct sensor_control *c, uint32_t wanted, int steady, uint64_t now, enum sensor_problem *problem) {
  *problem = SENSOR_FINE;
  if (c->waiting) {
    if (since(now, c->askedAt) < SENSOR_ANSWER_WAIT) return wanted != c->asked;
    *problem = SENSOR_NO_ANSWER;
    failed(c, now);
  } else if (!c->doubtful) {
    const uint64_t last = c->sampledAt > c->confirmedAt ? c->sampledAt : c->confirmedAt;
    if (!c->hertz && c->sampledAt > c->confirmedAt + SENSOR_STOP_LATE) *problem = SENSOR_STILL_RUNNING;
    else if (c->hertz && steady && since(now, last) >= SENSOR_SILENCE) *problem = SENSOR_SILENT;
    else if (!c->hertz && since(now, last) >= SENSOR_SILENCE) c->failures = 0;
    if (*problem != SENSOR_FINE) failed(c, now);
  }
  if (!c->doubtful) return wanted != c->hertz;
  return wanted != c->asked || now >= c->retry;
}

void sensor_control_ask(struct sensor_control *c, uint32_t wanted, uint32_t transaction, uint64_t now) {
  if (wanted != c->asked) c->failures = 0;
  c->asked = wanted;
  c->transaction = transaction;
  c->askedAt = now;
  c->waiting = c->doubtful = 1;
}

int sensor_control_result(struct sensor_control *c, uint32_t transaction, int accepted, uint64_t now) {
  if (!c->waiting || transaction != c->transaction) return 0;
  if (!accepted) { failed(c, now); return 1; }
  c->waiting = c->doubtful = 0;
  c->hertz = c->asked;
  c->confirmedAt = now;
  return 1;
}

void sensor_control_error(struct sensor_control *c, uint64_t now) {
  if (c->hertz || c->waiting) failed(c, now);
}

void sensor_control_sample(struct sensor_control *c, uint64_t now) {
  c->sampledAt = now;
  if (c->hertz && !c->doubtful) c->failures = 0;
}

int sensor_search_blocked(const struct sensor_search *s, uint64_t now) { return s->unsent && now < s->retry; }
int sensor_search_due(struct sensor_search *s, uint64_t now, int *missing) {
  *missing = 0;
  if (s->unsent) return !sensor_search_blocked(s, now);       /* 上一次还没有问出去 */
  if (!s->next) s->since = s->next = now;
  if (now < s->next) return 0;
  if (since(now, s->since) < SENSOR_SEARCH_EAGER) { s->next = now + SENSOR_SEARCH_FAST; return 1; }
  *missing = !s->pause;
  s->pause = !s->pause ? SENSOR_SEARCH_EAGER : s->pause < SENSOR_SEARCH_LAST / 2 ? s->pause * 2 : SENSOR_SEARCH_LAST;
  s->next = now + s->pause;
  return 1;
}
int sensor_search_unsent(struct sensor_search *s, uint64_t now) {
  uint32_t wait = SENSOR_SEARCH_FAST;
  for (uint32_t i = 0; i < s->unsent && wait < SENSOR_SEARCH_LAST; i++) wait *= 2;
  s->retry = now + (wait < SENSOR_SEARCH_LAST ? wait : SENSOR_SEARCH_LAST);
  s->unsent++;
  return !(s->unsent & (s->unsent - 1));
}
void sensor_search_sent(struct sensor_search *s, uint64_t now) {
  if (!s->unsent) return;
  /* 之前一直没有问到，所以现在才算开始找 */
  *s = (struct sensor_search){.since = now, .next = now + SENSOR_SEARCH_FAST};
}
void sensor_search_resumed(struct sensor_search *s, uint64_t now) { if (s->unsent) s->retry = now; }
