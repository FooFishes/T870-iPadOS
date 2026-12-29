#include "Nt36523.h"

int nvt_parse_info(const uint8_t data[NVT_INFO_SIZE], struct nvt_info *info) {
  if ((uint8_t)(data[0] + data[1]) != 0xFF) return 0;   // 版本号和它的反码
  info->version = data[0];
  info->columns = data[2];
  info->rows = data[3];
  info->width = (uint16_t)(data[4] << 8 | data[5]);
  info->height = (uint16_t)(data[6] << 8 | data[7]);
  return info->width != 0 && info->height != 0;
}

// 每根手指 6 字节：编号（高 5 位，从 1 起）和状态、x 高 8 位、y 高 8 位、x 和 y 的低 4 位、接触宽度、压力。
// 本机的压力总是 1，不使用
int nvt_parse_report(const uint8_t data[NVT_REPORT_SIZE], const struct nvt_info *info, struct nvt_contact contacts[NVT_CONTACTS]) {
  unsigned seen = 0;
  int count = 0;
  for (unsigned i = 0; i < NVT_CONTACTS; i++) {
    const uint8_t *entry = data + 6 * i;
    unsigned id = entry[0] >> 3, state = entry[0] & 7;
    if (id == 0 || id > NVT_CONTACTS) continue;
    if (state != 1 && state != 2 && state != 5 && state != 6) continue;   // 按下、移动、手掌、手套
    struct nvt_contact c = {
      .id = (uint8_t)(id - 1),
      .size = entry[4] ? entry[4] : 1,
      .x = (uint16_t)(entry[1] << 4 | entry[3] >> 4),
      .y = (uint16_t)(entry[2] << 4 | (entry[3] & 15)),
    };
    if (c.x > info->width || c.y > info->height || (seen >> id & 1)) return -1;
    seen |= 1u << id;
    contacts[count++] = c;
  }
  return count;
}
