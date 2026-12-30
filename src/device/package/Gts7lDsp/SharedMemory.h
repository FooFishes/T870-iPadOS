// SMEM：引导程序建立的一块公共内存，各个处理器在里面按编号找到彼此的数据。
// 布局见 Linux 的 drivers/soc/qcom/smem.c。只用 32 位访问，这样映射成设备内存也可以。在 tests/ 里有电脑上的测试
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

struct smem {
  volatile uint32_t *words;
  uint32_t bytes, items;
  uint32_t version;               // 11 表示公共部分是一张总表，12 表示公共部分也是一个分区
  uint32_t partitions;            // 分区表的位置，0 表示没有
};
enum { SMEM_GLOBAL = 0xfffe };    // 不属于某一对处理器的公共部分
// 成功返回 0，否则返回没有通过的检查：1 没有初始化，2 版本不认识，3 分区表不对
int smem_open(struct smem *s, volatile uint32_t *words, uint32_t bytes);
// 在本机处理器和 host 共用的分区里找，没有这个分区就在公共部分找。位置都从 SMEM 开头算起，单位字节
int smem_find(const struct smem *s, unsigned host, unsigned item, uint32_t *at, uint32_t *size);
// 新建一项。调用时要持有硬件锁。返回 1 表示新建，2 表示已经存在且够大，负数表示失败
int smem_allocate(const struct smem *s, unsigned host, unsigned item, uint32_t size, uint32_t *at);
// 供日志使用：第 index 个分区的两个处理器和已用长度，没有时返回 0
int smem_partition(const struct smem *s, unsigned index, uint32_t *hosts, uint32_t *size, uint32_t *used);

#ifdef __cplusplus
}
#endif
