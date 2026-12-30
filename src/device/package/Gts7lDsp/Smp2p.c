/* SPDX-License-Identifier: MIT */
#include "Smp2p.h"
#include "DspWords.h"

enum { marker, format, sides, counts, flags, entries, entryWords = 5, nameWords = 4, mostEntries = 16 };
static const uint32_t magic = 0x504d5324, version = 1, restartFeature = 1 << 8, restarted = 1, answered = 2;   /* $SMP */

uint32_t smp2p_item(unsigned from, unsigned to) {
  static const uint16_t first[6] = {427, 435, 443, 481, 0, 94};
  return from < 6 && to < 6 && from != to && first[from] && first[to] ? first[from] + to : 0;
}

/* 名字按 32 位字比较，不足 16 字节的部分为零 */
static uint32_t nameWord(const char *name, unsigned word) {
  uint32_t value = 0, length = 0;
  while (name[length] && length < 4 * nameWords - 1) length++;
  for (uint32_t i = 4 * word; i < 4 * word + 4 && i < length; i++) value |= (uint32_t)(uint8_t)name[i] << 8 * (i & 3);
  return value;
}

void smp2p_prepare(volatile uint32_t *out, unsigned local, unsigned remote) {
  out[marker] = 0;
  dsp_barrier();
  out[format] = version | restartFeature;
  out[sides] = local | remote << 16;
  out[counts] = mostEntries;
  out[flags] = 0;
  for (unsigned i = 0; i < mostEntries * entryWords; i++) out[entries + i] = 0;
}

int smp2p_add(volatile uint32_t *out, const char *name) {
  const uint32_t count = out[counts] >> 16;
  if (count >= mostEntries) return -1;
  for (unsigned i = 0; i < nameWords; i++) out[entries + count * entryWords + i] = nameWord(name, i);
  out[entries + count * entryWords + nameWords] = 0;
  dsp_barrier();
  out[counts] = mostEntries | (count + 1) << 16;
  return (int)count;
}

void smp2p_publish(volatile uint32_t *out) {
  dsp_barrier();
  out[marker] = magic;
  dsp_barrier();
}

void smp2p_set(volatile uint32_t *out, int entry, uint32_t value) {
  if (entry < 0 || entry >= mostEntries) return;
  out[entries + entry * entryWords + nameWords] = value;
  dsp_barrier();
}

static uint32_t entryCount(const volatile uint32_t *in) {
  if (in[marker] != magic || (in[format] & 0xff) != version) return 0;
  const uint32_t both = in[counts], room = both & 0xffff, count = both >> 16 < room ? both >> 16 : room;
  return count < mostEntries ? count : mostEntries;
}
int smp2p_entry(const volatile uint32_t *in, unsigned index, char *name, uint32_t *value) {
  if (index >= entryCount(in)) return 0;
  const volatile uint32_t *entry = in + entries + index * entryWords;
  for (unsigned i = 0; i < 4 * nameWords; i++) {
    const char c = (char)(entry[i / 4] >> 8 * (i & 3));
    name[i] = c && (c < 32 || c > 126) ? '?' : c;
  }
  name[4 * nameWords] = 0;
  *value = entry[nameWords];
  return 1;
}
int smp2p_read(const volatile uint32_t *in, const char *name, uint32_t *value) {
  const uint32_t count = entryCount(in);
  for (uint32_t i = 0; i < count; i++) {
    unsigned same = 0;
    for (unsigned w = 0; w < nameWords; w++) same += in[entries + i * entryWords + w] == nameWord(name, w);
    if (same == nameWords) { *value = in[entries + i * entryWords + nameWords]; return 1; }
  }
  return 0;
}

int smp2p_answer_restart(volatile uint32_t *out, const volatile uint32_t *in) {
  if (in[marker] != magic || !(in[format] & out[format] & restartFeature)) return 0;
  const uint32_t wanted = in[flags] & restarted ? answered : 0, now = out[flags];
  if ((now & answered) == wanted) return 0;
  out[flags] = (now & ~answered) | wanted;
  dsp_barrier();
  return 1;
}
