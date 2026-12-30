// 见 Record.h
// SPDX-License-Identifier: MIT
#include "Record.h"

static const char signature[8] = {'G', 'T', 'S', '7', 'D', 'U', 'A', 'L'};

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void put_le32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

uint32_t record_read(const uint8_t *block, uint32_t lba) {
  for (int i = 0; i < 8; i++) if (block[i] != (uint8_t)signature[i]) return 0;
  const uint32_t choice = le32(block + 16);
  if (le32(block + 8) != 1 || le32(block + 12) != lba || le32(block + 20) != ~choice) return 0;
  for (unsigned i = 24; i < RECORD_BLOCK; i++) if (block[i]) return 0;
  return choice == 1 || choice == 2 ? choice : 0;
}

void record_write(uint8_t *block, uint32_t lba, uint32_t choice) {
  for (unsigned i = 0; i < RECORD_BLOCK; i++) block[i] = i < 8 ? (uint8_t)signature[i] : 0;
  put_le32(block + 8, 1);
  put_le32(block + 12, lba);
  put_le32(block + 16, choice);
  put_le32(block + 20, ~choice);
}

// ---- 设备树（Devicetree Specification 第 5 章）----

uint32_t fdt_size(const uint8_t *tree) { return be32(tree) == 0xd00dfeed ? be32(tree + 4) : 0; }

static bool same(const uint8_t *text, size_t room, const char *wanted) {
  for (size_t i = 0; i < room; i++) {
    if (text[i] != (uint8_t)wanted[i]) return false;
    if (!wanted[i]) return true;
  }
  return false;
}

static void put_cells(uint8_t *p, uint32_t length, uint64_t value) {
  for (uint32_t i = 0; i < length; i++) p[i] = (uint8_t)(value >> (8 * (length - 1 - i)));
}

static uint64_t cells(const uint8_t *p, uint32_t length) {
  uint64_t value = 0;
  while (length--) value = value << 8 | *p++;
  return value;
}

bool fdt_find_initrd(uint8_t *tree, size_t limit, struct initrd *r) {
  const uint32_t total = fdt_size(tree);
  if (total < 40 || total > limit) return false;
  const uint32_t structure = be32(tree + 8), strings = be32(tree + 12);
  if (structure >= total || strings >= total) return false;
  *r = (struct initrd){0};
  int depth = 0;
  bool chosen = false;
  for (size_t at = structure; at + 4 <= total && !(r->at[0] && r->at[1]);) {
    const uint32_t token = be32(tree + at);
    at += 4;
    if (token == 1) {        // 节点开始
      depth++;
      if (depth == 2) chosen = same(tree + at, total - at, "chosen");
      while (at < total && tree[at]) at++;
      at = (at + 4) & ~(size_t)3;
    } else if (token == 2) { // 节点结束
      if (depth-- == 2) chosen = false;
    } else if (token == 3) { // 属性
      if (at + 8 > total) return false;
      const uint32_t size = be32(tree + at), name = be32(tree + at + 4);
      at += 8;
      if (size > total - at || name >= total - strings) return false;
      if (chosen && depth == 2 && (size == 4 || size == 8)) {
        const uint8_t *label = tree + strings + name;
        const size_t room = total - strings - name;
        const int which = same(label, room, "linux,initrd-start") ? 0 : same(label, room, "linux,initrd-end") ? 1 : -1;
        if (which >= 0) { r->at[which] = tree + at; r->length[which] = size; r->value[which] = cells(tree + at, size); }
      }
      at = (at + size + 3) & ~(size_t)3;
    } else if (token != 4) { // 9 是结尾，其他值无效
      break;
    }
  }
  return r->at[0] && r->at[1];
}

bool fdt_set_initrd(const struct initrd *r, uint64_t from, uint64_t to) {
  if ((r->length[0] == 4 && from >> 32) || (r->length[1] == 4 && to >> 32)) return false;
  put_cells(r->at[0], r->length[0], from);
  put_cells(r->at[1], r->length[1], to);
  return true;
}
