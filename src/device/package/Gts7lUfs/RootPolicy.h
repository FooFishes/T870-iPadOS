// iPadOS 系统分区的逐块校验。纯 C，不依赖内核，可以在电脑上直接测试。
//
// 信任的起点是 boot 镜像：它的设备树里有每个卷的记录（gts7l-root-policy），记录里有两层摘要的顶端。
// 摘要表放在名为 ipados-hashes 的分区，按记录的顺序排列，每个卷依次是：
//   目录：每个叶页的 SHA-256，补零到整页；记录里的 root 是整个目录的 SHA-256
//   叶页：每页 128 个 SHA-256，对应 128 个连续的 4 KiB 数据块，不足处补零
// 由 src/system/make-disk.py 生成。
#ifndef GTS7L_ROOT_POLICY_H
#define GTS7L_ROOT_POLICY_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { ROOT_BLOCK = 4096, ROOT_DIGEST = 32, ROOT_FANOUT = ROOT_BLOCK / ROOT_DIGEST, ROOT_RECORD = 80, ROOT_VOLUMES_MAX = 2 };

struct root_volume {
  char partition[25];       // GPT 分区名
  uint8_t uuid[16];         // APFS 卷的 UUID
  uint64_t blocks;          // 分区里受校验的块数，从分区开头算起
  uint8_t root[ROOT_DIGEST];
  uint64_t directory, leaves; // 在摘要分区里的起始块
  uint32_t directory_blocks, leaf_pages;
};
typedef void (*root_sha256)(const void *data, size_t length, uint8_t digest[ROOT_DIGEST]);

// 返回卷的个数，记录有任何问题时返回 0。hash_blocks 得到摘要分区需要的总块数
unsigned root_policy_parse(const uint8_t *data, size_t length, struct root_volume volumes[ROOT_VOLUMES_MAX], uint64_t *hash_blocks);
bool root_directory_valid(const struct root_volume *v, const uint8_t *directory, root_sha256 sha256);
bool root_leaf_valid(const struct root_volume *v, const uint8_t *directory, uint32_t page, const uint8_t *leaf, root_sha256 sha256);
// block 是卷内的块号，leaf 是第 block / ROOT_FANOUT 个叶页，已经通过 root_leaf_valid
bool root_block_valid(const struct root_volume *v, const uint8_t *leaf, uint64_t block, const uint8_t *data, root_sha256 sha256);
void root_uuid_text(const uint8_t uuid[16], char text[37]);

#ifdef __cplusplus
}
#endif
#endif
