// 在 ArmSmmu4KBuild 生成的 32 位、三级映射表里找到并改写某个地址的末级条目。只操作内存，测试在电脑上运行
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace slots {
constexpr uint64_t addressMask = 0x0000fffffffff000;
constexpr uint32_t pageBytes = 4096, perTable = 512;

// 覆盖 iova 所在 2 MiB 的那张末级表。pool 是整块表的物理地址，tablePages 是它的页数
inline volatile uint64_t *leaves(volatile uint64_t *tables, uint64_t pool, size_t tablePages, uint32_t iova) {
  size_t table = 0;
  for (unsigned shift = 30; shift >= 21; shift -= 9) {
    const uint64_t entry = tables[table * perTable + (iova >> shift & (perTable - 1))], at = entry & addressMask;
    if ((entry & 3) != 3 || at < pool || at >= pool + static_cast<uint64_t>(tablePages) * pageBytes) return nullptr;
    table = static_cast<size_t>((at - pool) / pageBytes);
  }
  return tables + table * perTable;
}

// 让 iova 起的 count 页指向 page(i)，权限等属性不变。先把每一页和每个条目都检查完再动手，不会只改一半
template <typename Page>
bool pointEach(volatile uint64_t *tables, uint64_t pool, size_t tablePages, uint32_t iova, uint32_t count, Page page) {
  for (unsigned pass = 0; pass < 2; pass++) {
    volatile uint64_t *table = nullptr;
    for (uint32_t i = 0; i < count; i++) {
      const uint32_t at = iova + i * pageBytes, index = at / pageBytes % perTable;
      if (!table || !index) table = leaves(tables, pool, tablePages, at);
      if (!table) return false;
      const uint64_t entry = table[index], target = page(i);
      if (pass) table[index] = (entry & ~addressMask) | target;
      else if (!(entry & 1) || !target || target & ~addressMask) return false;
    }
  }
  return true;
}
inline bool point(volatile uint64_t *tables, uint64_t pool, size_t tablePages, uint32_t iova, const uint64_t *pages, uint32_t count) {
  return pointEach(tables, pool, tablePages, iova, count, [pages](uint32_t i) { return pages[i]; });
}
// 指向一段连续的内存
inline bool pointRange(volatile uint64_t *tables, uint64_t pool, size_t tablePages, uint32_t iova, uint64_t base, uint32_t count) {
  return pointEach(tables, pool, tablePages, iova, count, [base](uint32_t i) { return base + static_cast<uint64_t>(i) * pageBytes; });
}

// 改写映射之后要让硬件丢掉缓存的旧条目。这一步失败时不知道硬件用的是新是旧，在有一次成功之前不再交出任何窗口。时间单位任意
struct SyncGuard {
  uint64_t retryAt;
  uint32_t failures;
  bool broken;

  // 现在可不可以改写。refresh 返回同步有没有成功；坏着的时候按 pause 的间隔再试
  template <typename Refresh>
  bool usable(uint64_t now, uint64_t pause, Refresh refresh) {
    if (!broken) return true;
    if (now < retryAt) return false;
    if (!refresh()) { failures++; retryAt = now + pause; return false; }
    broken = false;
    return true;
  }
  void failed(uint64_t now, uint64_t pause) { failures++; broken = true; retryAt = now + pause; }
};
}  // namespace slots
