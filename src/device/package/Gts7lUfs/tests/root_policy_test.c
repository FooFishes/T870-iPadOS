// RootPolicy.c 的测试。测试用的“摘要”只需要确定性和能区分内容，真正的 SHA-256 在 QEMU 里由内核计算。
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "RootPolicy.h"

static unsigned checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("失败 %d：%s\n", __LINE__, #x); } } while (0)

static void digest(const void *data, size_t length, uint8_t out[32]) {
  uint64_t h[4] = {1469598103934665603u, 2, 3, 4};
  const uint8_t *p = data;
  for (size_t i = 0; i < length; i++) { h[0] = (h[0] ^ p[i]) * 1099511628211u; h[1] += h[0]; h[2] ^= h[1] >> 7; h[3] += h[2] * 31; }
  memcpy(out, h, 32);
}
static void record(uint8_t *r, const char *name, uint64_t blocks, const uint8_t *root) {
  memset(r, 0, ROOT_RECORD);
  memcpy(r, name, strlen(name));
  for (int i = 0; i < 16; i++) r[24 + i] = (uint8_t)(i * 17);
  memcpy(r + 40, &blocks, 8);
  if (root) memcpy(r + 48, root, 32);
}

int main(void) {
  uint8_t policy[3 * ROOT_RECORD];
  struct root_volume v[ROOT_VOLUMES_MAX];
  uint64_t total;
  // 真实的尺寸
  record(policy, "ipados-os", 1483776, NULL);
  record(policy + 80, "ipados-systemos", 806400, NULL);
  CHECK(root_policy_parse(policy, 160, v, &total) == 2);
  CHECK(v[0].leaf_pages == 11592 && v[0].directory_blocks == 91 && v[0].directory == 0 && v[0].leaves == 91);
  CHECK(v[1].leaf_pages == 6300 && v[1].directory_blocks == 50 && v[1].directory == 11683 && v[1].leaves == 11733 && total == 18033);
  CHECK(!strcmp(v[1].partition, "ipados-systemos"));
  char text[37]; root_uuid_text(v[0].uuid, text);
  CHECK(!strcmp(text, "00112233-4455-6677-8899-AABBCCDDEEFF"));
  CHECK(!root_policy_parse(policy, 0, v, &total) && !root_policy_parse(policy, 79, v, &total) && !root_policy_parse(policy, 240, v, &total));
  record(policy, "", 1, NULL); CHECK(!root_policy_parse(policy, 80, v, &total));
  record(policy, "a", 0, NULL); CHECK(!root_policy_parse(policy, 80, v, &total));
  record(policy, "a", (1u << 24) + 1, NULL); CHECK(!root_policy_parse(policy, 80, v, &total));

  // 小卷：每一块都能通过，任何一层改动一位都会被发现
  enum { BLOCKS = 300 };
  uint8_t *data = malloc(BLOCKS * ROOT_BLOCK), *leaves = calloc(3, ROOT_BLOCK), *directory = calloc(1, ROOT_BLOCK), root[32];
  for (size_t i = 0; i < (size_t)BLOCKS * ROOT_BLOCK; i++) data[i] = (uint8_t)(i * 7 + i / 4096);
  for (int i = 0; i < BLOCKS; i++) digest(data + i * ROOT_BLOCK, ROOT_BLOCK, leaves + i * 32);
  for (int i = 0; i < 3; i++) digest(leaves + i * ROOT_BLOCK, ROOT_BLOCK, directory + i * 32);
  digest(directory, ROOT_BLOCK, root);
  record(policy, "small", BLOCKS, root);
  CHECK(root_policy_parse(policy, 80, v, &total) == 1 && v[0].leaf_pages == 3 && total == 4);
  CHECK(root_directory_valid(v, directory, digest));
  for (uint32_t i = 0; i < 3; i++) CHECK(root_leaf_valid(v, directory, i, leaves + i * ROOT_BLOCK, digest));
  CHECK(!root_leaf_valid(v, directory, 3, leaves, digest) && !root_leaf_valid(v, directory, 1, leaves, digest));
  for (uint64_t i = 0; i < BLOCKS; i++) {
    const uint8_t *leaf = leaves + i / ROOT_FANOUT * ROOT_BLOCK;
    CHECK(root_block_valid(v, leaf, i, data + i * ROOT_BLOCK, digest));
    CHECK(!root_block_valid(v, leaf, i, data + (i + 1) % BLOCKS * ROOT_BLOCK, digest)); // 换成别的块
    data[i * ROOT_BLOCK + i * 13 % ROOT_BLOCK] ^= 1;
    CHECK(!root_block_valid(v, leaf, i, data + i * ROOT_BLOCK, digest));
    data[i * ROOT_BLOCK + i * 13 % ROOT_BLOCK] ^= 1;
  }
  CHECK(!root_block_valid(v, leaves + 2 * ROOT_BLOCK, BLOCKS, data, digest));
  leaves[5000] ^= 1; CHECK(!root_leaf_valid(v, directory, 1, leaves + ROOT_BLOCK, digest));
  directory[4095] ^= 1; CHECK(!root_directory_valid(v, directory, digest));
  free(data); free(leaves); free(directory);
  printf("%s：%u 项检查，%u 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
