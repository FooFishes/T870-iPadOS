// 编译：gcc -Wall -Wextra -Werror -fsanitize=address,undefined -I.. nt36523_test.c ../Nt36523.c
#include "Nt36523.h"
#include <stdio.h>
#include <string.h>

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("%d: %s\n", __LINE__, #x); } } while (0)

static void finger(uint8_t *data, unsigned slot, unsigned id, unsigned state, unsigned x, unsigned y, unsigned size) {
  uint8_t *e = data + 6 * slot;
  e[0] = (uint8_t)(id << 3 | state); e[1] = (uint8_t)(x >> 4); e[2] = (uint8_t)(y >> 4);
  e[3] = (uint8_t)((x & 15) << 4 | (y & 15)); e[4] = (uint8_t)size; e[5] = 1;
}

int main(void) {
  struct nvt_info info;
  struct nvt_contact c[NVT_CONTACTS];
  uint8_t good[NVT_INFO_SIZE] = {0x24, 0xDB, 32, 50, 0x06, 0x40, 0x0A, 0x00}, data[NVT_REPORT_SIZE] = {0};
  CHECK(nvt_parse_info(good, &info) && info.version == 0x24 && info.columns == 32 && info.rows == 50 && info.width == 1600 && info.height == 2560);
  uint8_t bad[NVT_INFO_SIZE];
  memcpy(bad, good, sizeof bad); bad[1] = 0;
  CHECK(!nvt_parse_info(bad, &info));
  memcpy(bad, good, sizeof bad); bad[4] = bad[5] = 0;
  CHECK(!nvt_parse_info(bad, &info));
  CHECK(nvt_parse_info(good, &info));

  CHECK(nvt_parse_report(data, &info, c) == 0);
  for (unsigned x = 0; x <= 1600; x += 7)
    for (unsigned y = 0; y <= 2560; y += 11) {
      finger(data, 0, 3, 2, x, y, 9);
      CHECK(nvt_parse_report(data, &info, c) == 1 && c[0].id == 2 && c[0].x == x && c[0].y == y && c[0].size == 9);
    }
  memset(data, 0, sizeof data);
  for (unsigned i = 0; i < 10; i++) finger(data, i, 10 - i, 1, 100 * i, 200 * i, 0);
  CHECK(nvt_parse_report(data, &info, c) == 10);
  for (unsigned i = 0; i < 10; i++) CHECK(c[i].id == 9 - i && c[i].x == 100 * i && c[i].y == 200 * i && c[i].size == 1);
  finger(data, 4, 5, 3, 1, 1, 1);      // 未知状态当作没有按下
  CHECK(nvt_parse_report(data, &info, c) == 9);
  finger(data, 4, 31, 1, 1, 1, 1);     // 编号超出范围
  CHECK(nvt_parse_report(data, &info, c) == 9);
  finger(data, 4, 10, 1, 1, 1, 1);     // 与第 0 项重复
  CHECK(nvt_parse_report(data, &info, c) == -1);
  finger(data, 4, 6, 1, 1601, 1, 1);
  CHECK(nvt_parse_report(data, &info, c) == -1);
  memset(data, 0xFF, sizeof data);        // 总线没有应答时读到的全是 1
  CHECK(nvt_parse_report(data, &info, c) == 0);
  printf("%s：%d 项检查，%d 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
