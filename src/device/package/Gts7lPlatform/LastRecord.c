// 见 LastRecord.h
#include "LastRecord.h"
#include <stdbool.h>

#define LENGTH(text) (sizeof(text) - 1)
static const char cut[] = "[older lines left out]\n";

static bool starts(const uint8_t *bytes, const char *text, size_t length) { return __builtin_memcmp(bytes, text, length) == 0; }

size_t last_newest(const uint8_t *area, size_t size) {
  if (starts(area + size / 2, LAST_LATER, LENGTH(LAST_LATER))) return size / 2;
  return starts(area, LAST_FIRST, LENGTH(LAST_FIRST)) ? 0 : size;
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
