#include "PcieLogic.h"

enum { headers = 8, header_size = 16, entry_size = 24 };

static uint32_t half(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t word(const uint8_t *p) { return half(p) | half(p + 2) << 16; }

// 布局：版本、标记、8 个分类的头、校验和、保留，然后是各分类的条目和参数。偏移都从数据区算起
int command_db_find(const uint8_t *db, uint32_t size, const char *name, struct command_entry *found) {
  const uint32_t data = 8 + headers * header_size + 8;
  uint8_t id[8] = {0};
  for (unsigned i = 0; name[i]; i++) {
    if (i == sizeof(id)) return 0;
    id[i] = (uint8_t)name[i];
  }
  if (size < data || word(db + 4) != 0x0c0330db) return 0;
  for (unsigned i = 0; i < headers; i++) {
    const uint8_t *header = db + 8 + i * header_size;
    const uint32_t first = data + half(header + 2), values = data + half(header + 4), count = half(header + 6);
    if (!half(header)) break;
    for (uint32_t n = 0; n < count && first + (n + 1) * entry_size <= size; n++) {
      const uint8_t *entry = db + first + n * entry_size;
      unsigned same = 0;
      while (same < sizeof(id) && entry[same] == id[same]) same++;
      if (same < sizeof(id)) continue;
      found->address = word(entry + 16);
      found->length = half(entry + 20);
      found->data = db + values + half(entry + 22);
      return values + half(entry + 22) + found->length <= size;
    }
  }
  return 0;
}

static uint32_t bus_units(uint64_t rate, uint32_t width, uint32_t bytes, uint32_t unit) {
  const uint64_t value = rate * width / bytes * 1000 / unit;
  return value > 0x3fff ? 0x3fff : value ? (uint32_t)value : 1;
}

// 参数是单位（4 字节）和宽度（2 字节）。第 30 位让这一票立刻生效，第 29 位表示有效
uint32_t bus_vote(const struct command_entry *entry, uint32_t bytes, uint32_t average, uint32_t peak) {
  if (entry->length < 6 || !bytes) return 0;
  const uint32_t unit = word(entry->data), width = half(entry->data + 4);
  if (!unit || !width) return 0;
  return 1u << 30 | 1u << 29 | bus_units(average, width, bytes, unit) << 14 | bus_units(peak, width, bytes, unit);
}

// 间隔逐次变长：很快恢复的问题不多等，供电管理还忙时多给它一些时间
int pcie_persist(enum pcie_result (*attempt)(unsigned number), void (*rest)(unsigned milliseconds)) {
  static const unsigned pauses[PCIE_TRIES] = {0, 2000, 8000};
  for (unsigned i = 0; i < PCIE_TRIES; i++) {
    if (pauses[i]) rest(pauses[i]);
    const enum pcie_result result = attempt(i + 1);
    if (result != PCIE_FAILED) return result == PCIE_READY;
  }
  return 0;
}

uint32_t config_target(unsigned bus, unsigned device, unsigned function) { return bus << 24 | device << 19 | function << 16; }

// 本机设备树 qcom,pcie@1c00000 的 qcom,phy-sequence：先上电，最后解除复位并启动
const struct phy_write pcie_phy_setup[] = {
  {0x840, 0x3}, {0x94, 0x8}, {0x154, 0x34}, {0x16c, 0x8}, {0x58, 0xf}, {0xa4, 0x42}, {0x110, 0x24}, {0x11c, 0x3}, {0x118, 0xb4},
  {0x10c, 0x2}, {0x1bc, 0x11}, {0xbc, 0x82}, {0xd4, 0x3}, {0xd0, 0x55}, {0xcc, 0x55}, {0xb0, 0x1a}, {0xac, 0xa}, {0xc4, 0x68},
  {0xe0, 0x2}, {0xdc, 0xaa}, {0xd8, 0xab}, {0xb8, 0x34}, {0xb4, 0x14}, {0x158, 0x1}, {0x74, 0x6}, {0x7c, 0x16}, {0x84, 0x36},
  {0x78, 0x6}, {0x80, 0x16}, {0x88, 0x36}, {0x1b0, 0x1e}, {0x1ac, 0xca}, {0x1b8, 0x18}, {0x1b4, 0xa2}, {0x50, 0x7}, {0x10, 0x1},
  {0x1c, 0x31}, {0x20, 0x1}, {0x24, 0xde}, {0x28, 0x7}, {0x30, 0x4c}, {0x34, 0x6}, {0x29c, 0x12}, {0x284, 0x35}, {0x23c, 0x11},
  {0x51c, 0x3}, {0x518, 0x1c}, {0x524, 0x1e}, {0x4e8, 0x0}, {0x4ec, 0xe}, {0x4f0, 0x4a}, {0x4f4, 0xf}, {0x5b4, 0x4}, {0x434, 0x7f},
  {0x444, 0x70}, {0x510, 0x17}, {0x4d4, 0x4}, {0x4d8, 0x7}, {0x598, 0xd4}, {0x59c, 0x54}, {0x5a0, 0xdb}, {0x5a4, 0x3b}, {0x5a8, 0x31},
  {0x584, 0x24}, {0x588, 0xe4}, {0x58c, 0xec}, {0x590, 0x3b}, {0x594, 0x36}, {0x570, 0x3f}, {0x574, 0x3f}, {0x578, 0xff}, {0x57c, 0x7f},
  {0x580, 0x14}, {0x4fc, 0x0}, {0x4f8, 0xc0}, {0x460, 0x30}, {0x464, 0x0}, {0x5bc, 0xc}, {0x4dc, 0x1b}, {0x408, 0xc}, {0x414, 0x3},
  {0x5b8, 0x30}, {0x9a4, 0x1}, {0xc90, 0x0}, {0xc40, 0x1}, {0xc48, 0x1}, {0xc50, 0x0}, {0xcb4, 0x33}, {0xcbc, 0x0}, {0xce0, 0x58},
  {0xca4, 0xf}, {0x48, 0x90}, {0xc1c, 0xc1}, {0x988, 0x77}, {0x998, 0xb}, {0x8dc, 0xd}, {0x9ec, 0x12}, {0x800, 0x0}, {0x844, 0x3},
};
const unsigned pcie_phy_setup_count = sizeof(pcie_phy_setup) / sizeof(pcie_phy_setup[0]);
