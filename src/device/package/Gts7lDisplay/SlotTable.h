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

// 让 iova 起的 count 页指向 pages，权限等属性不变
inline bool point(volatile uint64_t *tables, uint64_t pool, size_t tablePages, uint32_t iova, const uint64_t *pages, uint32_t count) {
  volatile uint64_t *table = nullptr;
  for (uint32_t i = 0; i < count; i++, iova += pageBytes) {
    const uint32_t index = iova / pageBytes % perTable;
    if (!table || !index) table = leaves(tables, pool, tablePages, iova);
    if (!table || !(table[index] & 1) || pages[i] & ~addressMask) return false;
    table[index] = (table[index] & ~addressMask) | pages[i];
  }
  return true;
}
}  // namespace slots
