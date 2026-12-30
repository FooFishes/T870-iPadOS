// 网卡能访问的那块内存的分配。只用 C，在 tests/ 里有电脑上的测试
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { WIFI_UNIT = 1024, WIFI_ALIGN_MOST = 8 << 20 };
struct wifi_window {
  uint8_t *base;
  uint64_t bus;                    // 网卡看到的起始地址
  uint32_t units, next, used, most;
  uint64_t *taken;                 // 每个单元一位
  uint32_t *lengths;               // 每段的长度，记在第一个单元上
};
// 返回第一个单元的编号，没有空间时返回 -1。地址按大小对齐到 2 的幂，最多 8 MiB：网卡固件用自己的地址映射访问整块内存，要求这样的对齐
int64_t wifi_window_take(struct wifi_window *w, uint64_t bytes);
int wifi_window_give(struct wifi_window *w, const void *address);
uint64_t wifi_window_bus(const struct wifi_window *w, const void *address, uint64_t bytes);   // 不完全在这块内存里时返回 0

#ifdef __cplusplus
}
#endif
