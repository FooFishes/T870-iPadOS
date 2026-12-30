// 测试用的小设备树：/memory、/chosen（带 ramdisk 的位置）、/soc。cell 是两个属性各占的字节数
#pragma once
#include <stdint.h>
#include <string.h>

static uint8_t *tree_put(uint8_t *p, uint64_t value, int bytes) {
  for (int i = 0; i < bytes; i++) p[i] = (uint8_t)(value >> (8 * (bytes - 1 - i)));
  return p + bytes;
}
static uint8_t *tree_node(uint8_t *p, const char *name) {
  p = tree_put(p, 1, 4);
  const size_t length = strlen(name) + 1, padded = (length + 3) & ~(size_t)3;
  memset(p, 0, padded);
  memcpy(p, name, length);
  return p + padded;
}
static uint8_t *tree_property(uint8_t *p, uint32_t name, uint64_t value, int bytes) {
  return tree_put(tree_put(tree_put(tree_put(p, 3, 4), (uint32_t)bytes, 4), name, 4), value, bytes);
}

// 写进 tree，返回长度
static uint32_t make_tree(uint8_t *tree, uint64_t from, uint64_t to, int cell) {
  static const char strings[] = "reg\0linux,initrd-start\0linux,initrd-end";
  uint8_t *p = tree + 56;
  memset(tree, 0, 56);
  p = tree_node(p, "");
  p = tree_property(tree_node(p, "memory"), 0, 0x80000000, 8);
  p = tree_put(p, 2, 4);
  p = tree_node(p, "chosen");
  p = tree_property(p, 0, 7, 4);
  p = tree_property(p, 4, from, cell);
  p = tree_property(p, 23, to, cell);
  p = tree_put(p, 2, 4);
  p = tree_property(tree_node(p, "soc"), 4, 0x1234, cell);   // 同名的属性在别的节点里不算
  p = tree_put(tree_put(tree_put(p, 2, 4), 2, 4), 9, 4);
  const uint32_t at = (uint32_t)(p - tree), total = at + sizeof strings;
  memcpy(p, strings, sizeof strings);
  const uint32_t head[] = {0xd00dfeed, total, 56, at, 40, 17, 16, 0, sizeof strings, at - 56};
  for (unsigned i = 0; i < 10; i++) tree_put(tree + 4 * i, head[i], 4);
  return total;
}
