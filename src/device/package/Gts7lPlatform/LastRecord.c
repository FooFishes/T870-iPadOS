// 见 LastRecord.h
#include "LastRecord.h"

#define LENGTH(text) (sizeof(text) - 1)
static const char cut[] = "[older lines left out]\n";

static bool starts(const uint8_t *bytes, const char *text, size_t length) { return __builtin_memcmp(bytes, text, length) == 0; }

size_t last_newest(const uint8_t *area, size_t size) {
  if (starts(area + size / 2, LAST_LATER, LENGTH(LAST_LATER))) return size / 2;
  return starts(area, LAST_FIRST, LENGTH(LAST_FIRST)) ? 0 : size;
}

// 从 at 开始找 name，把它后面直到行尾的内容接在 text 后面。内容正好是 wanted 时返回 true
static bool ended(const uint8_t *area, size_t size, size_t at, const char *name, size_t length, const char *wanted, char *text, size_t room) {
  size_t used = __builtin_strlen(text), same = 0;
  enum { Head = 1024 };                                  // 这几行都在开头
  const size_t end = size - at > Head ? at + Head : size;
  while (at + length < end && !starts(area + at, name, length)) at++;
  if (at + length >= end) return false;
  if (used && used + 2 < room) { text[used++] = ','; text[used++] = ' '; }
  for (size_t i = 1; i < length && used + 1 < room; i++) if (name[i] != ':') text[used++] = (char)area[at + i];
  for (at += length; at < end && area[at] != '\n'; at++) {
    if (used + 1 < room) text[used++] = (char)area[at];
    if (same <= __builtin_strlen(wanted)) same = wanted[same] && (char)area[at] == wanted[same] ? same + 1 : (size_t)-1;
  }
  text[used] = 0;
  return same == __builtin_strlen(wanted);
}
bool last_ended(const uint8_t *area, size_t size, char *text, size_t room) {
  const size_t at = last_newest(area, size);
  text[0] = 0;
  if (at == size) return false;
  const bool storage = ended(area, size, at, LAST_STORAGE, LENGTH(LAST_STORAGE), LAST_WRITTEN, text, room);
  return ended(area, size, at, LAST_VOLUMES, LENGTH(LAST_VOLUMES), LAST_LEFT, text, room) && storage;
}

size_t last_length(const uint8_t *bytes, size_t size) {
  while (size > 1 && bytes[size - 1] == '\n' && bytes[size - 2] == '\n') size--;
  return size;
}

void last_keep(uint8_t *area, size_t size) {
  const size_t half = size / 2, at = last_newest(area, size);
  if (at == size) return;
  size_t length;
  if (at) {
    const size_t extra = LENGTH(LAST_LATER) - LENGTH(LAST_FIRST);   // 换回平时的开头
    length = last_length(area + half + extra, half - extra);
    __builtin_memmove(area, area + half + extra, length);
  } else {
    length = last_length(area, size);
    if (length > half) {
      size_t head = 0;                    // 控制台日志之前的部分全部留下，它比四分之一略多
      while (head < half * 3 / 4 && !starts(area + head, LAST_CONSOLE, LENGTH(LAST_CONSOLE))) head++;
      head = head < half * 3 / 4 ? head + LENGTH(LAST_CONSOLE) : 1024;
      __builtin_memcpy(area + head, cut, LENGTH(cut));
      head += LENGTH(cut);
      __builtin_memmove(area + head, area + length - (half - head), half - head);
      length = half;
    }
  }
  __builtin_memset(area + length, '\n', size - length);
}

static bool change(struct last_gate *g, uint32_t from, uint32_t to) {
  return __atomic_compare_exchange_n(&g->state, &from, to, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
void last_ready(struct last_gate *g) { change(g, LAST_OFF, LAST_READY); }
bool last_clear_begin(struct last_gate *g) { return change(g, LAST_READY, LAST_CLEARING); }
void last_clear_end(struct last_gate *g) { change(g, LAST_CLEARING, LAST_READY); }

enum last_state last_take(struct last_gate *g, bool force) {
  if (change(g, LAST_READY, LAST_TAKEN) || (force && change(g, LAST_CLEARING, LAST_TAKEN))) return LAST_TAKEN;
  // 刚才还在清空、现在已经做完时，也请调用者再来一次
  const uint32_t state = __atomic_load_n(&g->state, __ATOMIC_SEQ_CST);
  return state == LAST_CLEARING || state == LAST_READY ? LAST_CLEARING : LAST_OFF;
}
