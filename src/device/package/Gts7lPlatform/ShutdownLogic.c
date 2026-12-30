// 见 ShutdownLogic.h
#include "ShutdownLogic.h"

enum { HALT = 0x08 }; // bsd/sys/reboot.h 的 RB_HALT

void shutdown_watch_begin(struct shutdown_watch *w, uint64_t now, uint32_t limit_ms, uint64_t mark) {
  *w = (struct shutdown_watch){.began = now, .moved = now, .mark = mark, .limit = limit_ms};
}

bool shutdown_watch_expired(struct shutdown_watch *w, uint64_t now, uint64_t mark, bool storage) {
  if (mark != w->mark) { w->mark = mark; w->moved = now; }
  if (!w->limit || now - w->began < w->limit) return false;
  if (!storage || now - w->moved >= SHUTDOWN_QUIET_MS) return true;
  return now - w->began >= (uint64_t)w->limit + SHUTDOWN_EXTRA_MS;
}

void shutdown_settle_begin(struct shutdown_settle *s, uint64_t now, uint64_t commands) {
  *s = (struct shutdown_settle){.began = now, .moved = now, .mark = commands};
}

enum shutdown_settled shutdown_settle(struct shutdown_settle *s, uint64_t now, uint64_t commands, uint32_t waiting, bool synced, bool storage) {
  // 同步返回之前的安静不算：它自己可能还没有轮到
  if (commands != s->mark || waiting || !synced) { s->mark = commands; s->moved = now; }
  if (!storage) return SHUTDOWN_NO_STORAGE;
  if (now - s->moved >= SHUTDOWN_IDLE_MS) return SHUTDOWN_IDLE;
  if (now - s->began < SHUTDOWN_SETTLE_MS) return SHUTDOWN_WAIT;
  return synced ? SHUTDOWN_STILL_BUSY : SHUTDOWN_NOT_SYNCED;
}

bool shutdown_restarts(bool known, int howto) { return known && !(howto & HALT); }

enum shutdown_volumes shutdown_volumes(const struct shutdown_count *c) {
  if (c->writable) return SHUTDOWN_MOUNTED;
  return c->before && c->released >= c->before && c->total && c->total >= c->listed ? SHUTDOWN_UNMOUNTED : SHUTDOWN_UNKNOWN;
}
