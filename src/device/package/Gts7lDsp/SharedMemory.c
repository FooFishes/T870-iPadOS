/* SPDX-License-Identifier: MIT */
#include "SharedMemory.h"
#include "DspWords.h"

enum {
  loaderVersion = 92, initialized = 192, reserved = 204, contents = 208, contentBytes = 16,   /* 开头的总表 */
  tableRoom = 4096, tableHeader = 32, tableEntry = 48, infoItems = 16,                         /* 末尾 4 KiB 里的分区表 */
  partitionHeader = 32, itemHeader = 16,
  fixedItems = 8, mostItems = 512, localHost = 0,
};
static const uint32_t tableMagic = 0x434f5424, infoMagic = 0x49494953, partitionMagic = 0x54525024, canary = 0xa5a5;  /* $TOC SIII $PRT */

static uint32_t get(const struct smem *s, uint32_t at) { return s->words[at / 4]; }

int smem_open(struct smem *s, volatile uint32_t *words, uint32_t bytes) {
  *s = (struct smem){words, bytes, mostItems, 0, 0};
  if (bytes < contents + tableRoom || get(s, initialized) != 1 || get(s, reserved)) return 1;
  s->version = get(s, loaderVersion) >> 16;
  if (s->version != 11 && s->version != 12) return 2;
  const uint32_t table = bytes - tableRoom;
  if (get(s, table) != tableMagic) return s->version == 12 ? 3 : 0;
  const uint32_t count = get(s, table + 8), info = table + tableHeader + tableEntry * count;
  if (get(s, table + 4) != 1 || count > (tableRoom - tableHeader) / tableEntry) return 3;
  s->partitions = table;
  if (info + infoItems + 4 <= bytes && get(s, info) == infoMagic) s->items = get(s, info + infoItems) & 0xffff;
  return 0;
}

/* 分区的位置，不合格时返回 0 */
static uint32_t partition(const struct smem *s, unsigned a, unsigned b, uint32_t *size, uint32_t *line) {
  if (!s->partitions) return 0;
  const uint32_t count = get(s, s->partitions + 8);
  for (uint32_t i = 0; i < count; i++) {
    const uint32_t entry = s->partitions + tableHeader + tableEntry * i, at = get(s, entry), hosts = get(s, entry + 12);
    if (!at || (hosts != (a | b << 16) && hosts != (b | a << 16))) continue;
    *size = get(s, entry + 4);
    *line = get(s, entry + 16);
    if (!*line) *line = itemHeader;
    if (at & 7 || at > s->bytes || *size < partitionHeader || *size > s->bytes - at || *line > 4096 || *line & 15) return 0;
    if (get(s, at) != partitionMagic || get(s, at + 4) != hosts || get(s, at + 8) != *size) return 0;
    const uint32_t up = get(s, at + 12), down = get(s, at + 16);
    return up >= partitionHeader && up <= down && down <= *size ? at : 0;
  }
  return 0;
}

/* 找到时返回 1，没有时返回 0，结构不对时返回 -1 */
static int search(const struct smem *s, uint32_t base, uint32_t size, uint32_t line, unsigned item, uint32_t *at, uint32_t *length) {
  const uint32_t up = base + get(s, base + 12), down = base + get(s, base + 16);
  for (uint32_t p = base + partitionHeader; p < up;) {
    if (up - p < itemHeader) return -1;
    const uint32_t id = get(s, p), room = get(s, p + 4), padding = get(s, p + 8);
    if ((id & 0xffff) != canary || room > up - p - itemHeader || padding >> 16 > up - p - itemHeader - room || (padding & 0xffff) > room) return -1;
    if (id >> 16 == item) { *at = p + itemHeader + (padding >> 16); *length = room - (padding & 0xffff); return 1; }
    p += itemHeader + (padding >> 16) + room;
  }
  /* 可以缓存的部分从末尾往前排：每项的说明在数据后面，占整数个缓存行 */
  const uint32_t header = (itemHeader + line - 1) & ~(line - 1);
  for (uint32_t end = base + size; end > down;) {
    if (end - down < header) return -1;
    const uint32_t p = end - header, id = get(s, p), room = get(s, p + 4), padding = get(s, p + 8) & 0xffff;
    if ((id & 0xffff) != canary || room > p - down || padding > room || room & 3) return -1;
    if (id >> 16 == item) { *at = p - room; *length = room - padding; return 1; }
    end = p - room;
  }
  return 0;
}

int smem_find(const struct smem *s, unsigned host, unsigned item, uint32_t *at, uint32_t *size) {
  uint32_t room = 0, line = 0, base = host == SMEM_GLOBAL ? 0 : partition(s, localHost, host, &room, &line);
  if (!base && s->version == 12) base = partition(s, SMEM_GLOBAL, SMEM_GLOBAL, &room, &line);
  if (base) return search(s, base, room, line, item, at, size) == 1;
  if (s->version != 11 || item >= mostItems) return 0;
  const uint32_t entry = contents + contentBytes * item;
  if (!get(s, entry) || get(s, entry + 12) & ~3u) return 0;
  *at = get(s, entry + 4);
  *size = get(s, entry + 8);
  return *at <= s->bytes && *size <= s->bytes - *at;
}

int smem_allocate(const struct smem *s, unsigned host, unsigned item, uint32_t size, uint32_t *at) {
  uint32_t room = 0, line = 0, length = 0;
  if (item < fixedItems || item >= s->items || !size || size > s->bytes) return -1;
  const uint32_t base = partition(s, localHost, host, &room, &line);
  if (!base) return -2;                       /* 本机给每个协处理器都分了区，没有就不去动公共部分 */
  const int found = search(s, base, room, line, item, at, &length);
  if (found) return found == 1 && length >= size ? 2 : -3;
  const uint32_t up = get(s, base + 12), down = get(s, base + 16), padded = (size + 7) & ~7u, p = base + up;
  if (itemHeader + padded > down - up) return -4;
  s->words[p / 4] = canary | item << 16;
  s->words[p / 4 + 1] = padded;
  s->words[p / 4 + 2] = padded - size;
  s->words[p / 4 + 3] = 0;
  for (uint32_t i = 0; i < padded; i += 4) s->words[(p + itemHeader + i) / 4] = 0;
  dsp_barrier();
  s->words[(base + 12) / 4] = up + itemHeader + padded;
  dsp_barrier();
  *at = p + itemHeader;
  return 1;
}

int smem_partition(const struct smem *s, unsigned index, uint32_t *hosts, uint32_t *size, uint32_t *used) {
  if (!s->partitions || index >= get(s, s->partitions + 8)) return 0;
  const uint32_t entry = s->partitions + tableHeader + tableEntry * index, at = get(s, entry);
  *hosts = get(s, entry + 12);
  *size = get(s, entry + 4);
  /* 别的处理器之间的分区受硬件保护，碰一下就可能使整机停住。Linux 也只读有本机一份的分区 */
  const unsigned a = *hosts & 0xffff, b = *hosts >> 16;
  const int ours = a == localHost || b == localHost || (a == SMEM_GLOBAL && b == SMEM_GLOBAL);
  *used = ours && at && at <= s->bytes - partitionHeader && !(at & 3) && get(s, at) == partitionMagic ? get(s, at + 12) : 0;
  return 1;
}
