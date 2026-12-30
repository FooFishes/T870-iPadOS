// 编译：g++ -std=c++17 -fsanitize=address,undefined -I<UniXNU>/kits/ArmSmmu4K -I.. slot_table_test.cpp ArmSmmu4K.o
#include <cstdio>
#include <map>
#include <vector>
#include "ArmSmmu4K.h"
#include "../SlotTable.h"

namespace {
unsigned checks, failures;
void expect(bool ok, const char *what) { checks++; if (!ok) { failures++; printf("失败：%s\n", what); } }

constexpr uint32_t windows = 0x40000000, windowBytes = 32u << 20;
constexpr uint64_t pool = 0xd0000000, base = 0x9c000000, end = 0x9e300000;

// 像硬件一样逐级查表，返回 0 表示没有映射
uint64_t walk(const std::vector<uint64_t> &tables, uint32_t iova, uint64_t *attributes = nullptr) {
  uint64_t table = 0, entry = 0;
  for (const unsigned shift : {30u, 21u, 12u}) {
    entry = tables[table * 512 + (iova >> shift & 511)];
    if ((entry & 3) != 3) return 0;
    if (shift != 12) table = ((entry & slots::addressMask) - pool) / 4096;
  }
  if (attributes) *attributes = entry & ~slots::addressMask;
  return entry & slots::addressMask;
}
}  // namespace

int main() {
  std::vector<uint64_t> tables(128 * 512);
  ArmSmmu4KRange ranges[5];
  for (uint32_t i = 0; i < 4; i++) ranges[i] = {windows + i * windowBytes, base, windowBytes, ArmSmmu4KRead, 0, 2};
  ranges[4] = {base, base, end - base, ArmSmmu4KRead, 0, 2};
  const ArmSmmu4KConfig config = {32, 36, pool, (4 * windowBytes + (end - base)) / 4096};
  ArmSmmu4KResult result;
  expect(ArmSmmu4KBuild(&config, ranges, 5, tables.data(), 128, &result) == ArmSmmu4KSuccess, "建表");
  expect(result.table_pages <= 128, "表的大小");
  for (uint64_t at = base; at < end; at += 4096) expect(walk(tables, static_cast<uint32_t>(at)) == at, "引导程序的内存地址不变");
  expect(!walk(tables, windows - 4096) && !walk(tables, windows + 4 * windowBytes) && !walk(tables, static_cast<uint32_t>(end)), "其余地址没有映射");

  uint64_t before, after;
  walk(tables, windows + windowBytes, &before);
  std::vector<uint64_t> pages;
  for (uint32_t i = 0; i < 4001; i++) pages.push_back(0x1c0000000 + (i * 2654435761u % 100000) * 4096ull);
  expect(slots::point(tables.data(), pool, result.table_pages, windows + windowBytes, pages.data(), 4001), "指向新的画面");
  for (uint32_t i = 0; i < 4001; i++) expect(walk(tables, windows + windowBytes + i * 4096, &after) == pages[i] && after == before, "新画面的每一页");
  expect(walk(tables, windows + windowBytes + 4001 * 4096) == base + 4001 * 4096, "没有写过头");
  expect(walk(tables, windows + windowBytes - 4096) == base + windowBytes - 4096, "前一个窗口不变");
  for (uint64_t at = base; at < end; at += 4096) expect(walk(tables, static_cast<uint32_t>(at)) == at, "引导程序的内存仍然不变");

  const uint64_t odd = 0x1000000010;
  expect(!slots::point(tables.data(), pool, result.table_pages, windows, &odd, 1), "没有对齐的页");
  expect(!slots::point(tables.data(), pool, result.table_pages, windows + 4 * windowBytes, pages.data(), 1), "窗口之外");

  // 最后一页无效，或者写到没有映射的地方：整张表都不能变
  const std::vector<uint64_t> untouched = tables;
  std::vector<uint64_t> broken = pages;
  for (const uint64_t bad : {uint64_t{0}, pages[0] + 16, uint64_t{1} << 48}) {
    broken.back() = bad;
    expect(!slots::point(tables.data(), pool, result.table_pages, windows + 2 * windowBytes, broken.data(), 4001) && tables == untouched, "末页无效时什么也不改");
  }
  expect(!slots::point(tables.data(), pool, result.table_pages, windows + 4 * windowBytes - 4000 * 4096, pages.data(), 4001) && tables == untouched, "越过末尾时什么也不改");
  std::vector<uint64_t> cut = tables;
  slots::leaves(cut.data(), pool, result.table_pages, windows + 3 * windowBytes + (10u << 20))[7] = 0;
  const std::vector<uint64_t> holed = cut;
  expect(!slots::point(cut.data(), pool, result.table_pages, windows + 3 * windowBytes, pages.data(), 4001) && cut == holed, "中间缺一项时什么也不改");
  // 指回引导程序的内存
  expect(slots::pointRange(tables.data(), pool, result.table_pages, windows + windowBytes, base, windowBytes / 4096), "指回原来的内存");
  bool same = true;
  for (uint32_t i = 0; i < windowBytes / 4096; i++) same = same && walk(tables, windows + windowBytes + i * 4096) == base + i * 4096ull;
  expect(same && walk(tables, windows + windowBytes, &after) && after == before, "整个窗口都指回去");

  // 同步失败以后停用，隔一段时间再试，成功后恢复
  slots::SyncGuard guard = {};
  unsigned asked = 0;
  bool works = false;
  auto refresh = [&] { asked++; return works; };
  expect(guard.usable(0, 100, refresh) && !asked, "正常时不多做一次同步");
  guard.failed(1000, 100);
  for (uint64_t now = 1000; now < 2000; now += 10) expect(!guard.usable(now, 100, refresh), "没有恢复之前不能用");
  expect(asked >= 5 && asked <= 10, "重试有间隔");
  works = true;
  expect(guard.usable(5000, 100, refresh) && guard.usable(5001, 100, refresh) && !guard.broken && guard.failures == asked, "成功一次以后恢复");
  printf("%u 项检查，%u 项失败\n", checks, failures);
  return failures != 0;
}
