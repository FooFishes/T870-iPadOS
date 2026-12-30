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

bool shutdown_wait_more(enum shutdown_settled result, unsigned rounds, bool urgent) {
  return (result == SHUTDOWN_NOT_SYNCED || result == SHUTDOWN_STILL_BUSY) && rounds < SHUTDOWN_ROUNDS && !urgent;
}

void shutdown_count_begin(struct shutdown_count *c) { *c = (struct shutdown_count){.listed = -1}; }

void shutdown_count_add(struct shutdown_count *c, uint64_t id) {
  if (c->before < SHUTDOWN_VOLUMES) c->id[c->before] = id;
  c->before++;   // 记不下的永远等不到卸载成功，结论就是不知道
}

void shutdown_count_released(struct shutdown_count *c, uint64_t id) {
  for (unsigned i = 0; i < c->before && i < SHUTDOWN_VOLUMES; i++)
    if (c->id[i] == id) { __atomic_fetch_or(&c->released, 1u << i, __ATOMIC_SEQ_CST); return; }
}

enum shutdown_volumes shutdown_volumes(const struct shutdown_count *c) {
  if (c->writable) return SHUTDOWN_MOUNTED;
  const bool all = c->before && c->before <= SHUTDOWN_VOLUMES && c->released == (1u << c->before) - 1;
  return all && c->listed >= 0 && c->total && c->total >= (unsigned)c->listed ? SHUTDOWN_UNMOUNTED : SHUTDOWN_UNKNOWN;
}
