#include "RootPolicy.h"

static bool same(const uint8_t *a, const uint8_t *b) {
  uint8_t difference = 0;
  for (unsigned i = 0; i < ROOT_DIGEST; i++) difference |= a[i] ^ b[i];
  return !difference;
}

unsigned root_policy_parse(const uint8_t *data, size_t length, struct root_volume volumes[ROOT_VOLUMES_MAX], uint64_t *hash_blocks) {
  unsigned count = (unsigned)(length / ROOT_RECORD);
  uint64_t at = 0;
  if (!data || !count || length % ROOT_RECORD || length / ROOT_RECORD > ROOT_VOLUMES_MAX) return 0;
  for (unsigned n = 0; n < count; n++, data += ROOT_RECORD) {
    struct root_volume *v = &volumes[n];
    for (unsigned i = 0; i < 24; i++) v->partition[i] = (char)data[i];
    v->partition[24] = 0;
    for (unsigned i = 0; i < 16; i++) v->uuid[i] = data[24 + i];
    v->blocks = 0;
    for (unsigned i = 0; i < 8; i++) v->blocks |= (uint64_t)data[40 + i] << 8 * i;
    for (unsigned i = 0; i < ROOT_DIGEST; i++) v->root[i] = data[48 + i];
    // 上限 64 GiB，下面的计算都不会溢出
    if (!v->partition[0] || !v->blocks || v->blocks > 1u << 24) return 0;
    v->leaf_pages = (uint32_t)((v->blocks + ROOT_FANOUT - 1) / ROOT_FANOUT);
    v->directory_blocks = (v->leaf_pages + ROOT_FANOUT - 1) / ROOT_FANOUT;
    v->directory = at;
    v->leaves = at + v->directory_blocks;
    at = v->leaves + v->leaf_pages;
  }
  *hash_blocks = at;
  return count;
}

bool root_directory_valid(const struct root_volume *v, const uint8_t *directory, root_sha256 sha256) {
  uint8_t digest[ROOT_DIGEST];
  sha256(directory, (size_t)v->directory_blocks * ROOT_BLOCK, digest);
  return same(digest, v->root);
}

bool root_leaf_valid(const struct root_volume *v, const uint8_t *directory, uint32_t page, const uint8_t *leaf, root_sha256 sha256) {
  uint8_t digest[ROOT_DIGEST];
  if (page >= v->leaf_pages) return false;
  sha256(leaf, ROOT_BLOCK, digest);
  return same(digest, directory + (size_t)page * ROOT_DIGEST);
}

bool root_block_valid(const struct root_volume *v, const uint8_t *leaf, uint64_t block, const uint8_t *data, root_sha256 sha256) {
  uint8_t digest[ROOT_DIGEST];
  if (block >= v->blocks) return false;
  sha256(data, ROOT_BLOCK, digest);
  return same(digest, leaf + block % ROOT_FANOUT * ROOT_DIGEST);
}

void root_uuid_text(const uint8_t uuid[16], char text[37]) {
  static const char hex[] = "0123456789ABCDEF";
  unsigned at = 0;
  for (unsigned i = 0; i < 16; i++) {
    if (i == 4 || i == 6 || i == 8 || i == 10) text[at++] = '-';
    text[at++] = hex[uuid[i] >> 4];
    text[at++] = hex[uuid[i] & 15];
  }
  text[at] = 0;
}
