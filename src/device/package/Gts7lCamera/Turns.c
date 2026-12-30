#include "Turns.h"

enum turn_answer turn_start(struct turns *t, const void *owner) {
  if (t->phase == TURN_RUNNING) return TURN_NO;
  if (t->phase != TURN_FREE) return TURN_WAIT;
  t->phase = TURN_STARTING;
  t->owner = owner;
  if (!++t->number) t->number = 1;                  // 0 有别的意思
  return TURN_GO;
}

void turn_started(struct turns *t, bool ok) { t->phase = ok ? TURN_RUNNING : TURN_FREE; }

enum turn_answer turn_stop(struct turns *t, const void *owner, uint32_t number) {
  if (t->phase == TURN_FREE || t->owner != owner || (number && number != t->number)) return TURN_NO;
  if (t->phase != TURN_RUNNING) return TURN_WAIT;
  t->phase = TURN_STOPPING;
  return TURN_GO;
}

void turn_stopped(struct turns *t) { t->phase = TURN_FREE; }

bool turn_running(const struct turns *t, const void *owner, uint32_t number) {
  return t->phase == TURN_RUNNING && t->owner == owner && t->number == number;
}

void lease_give(struct lease *l, const void *owner, uint32_t number, int buffer) { *l = (struct lease){owner, number, buffer}; }

bool lease_return(struct lease *l, const void *owner, uint32_t number) {
  if (!l->number || l->owner != owner || (number && number != l->number)) return false;
  *l = (struct lease){0};
  return true;
}
