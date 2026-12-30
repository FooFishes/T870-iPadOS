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

bool shutdown_restarts(bool known, int howto) { return known && !(howto & HALT); }
