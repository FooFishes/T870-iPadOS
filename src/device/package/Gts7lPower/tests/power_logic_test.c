// 编译：gcc -Wall -Wextra -Werror -fsanitize=address,undefined -I.. power_logic_test.c ../PowerLogic.c
#include "PowerLogic.h"
#include <stdio.h>

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("%d: %s\n", __LINE__, #x); } } while (0)

int main(void) {
  struct battery_state s;
  CHECK(battery_decode(0x5380, 0x1C80, 0xC800, 0x0100, 12345, &s));
  CHECK(s.percent == 84 && s.millivolts == 4000 && s.milliamps == 200 && s.tenths == 285 && s.cycles == 123);
  CHECK(battery_decode(0x6440, 0xFB00, 0xC800, 0xFF00, 0, &s) && s.percent == 100 && s.milliamps == -200 && s.tenths == -50);
  CHECK(battery_decode(0x0010, 0x1900, 0xA000, 0, 0, &s) && s.percent == 1);      // 从不报 0
  CHECK(!battery_decode(0, 0, 0, 0, 0, &s));                                       // 总线没有数据
  CHECK(!battery_decode(0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, &s));
  CHECK(!battery_decode(0x3200, 0x7000, 0xC800, 0, 0, &s));                        // 112 度

  struct button_filter f = {0, 0};
  uint8_t stable = 9;
  CHECK(!buttons_changed(&f, 0, &stable) && stable == 0);
  CHECK(!buttons_changed(&f, 2, &stable) && stable == 0);                          // 第一次读到
  CHECK(buttons_changed(&f, 2, &stable) && stable == 2);
  CHECK(!buttons_changed(&f, 2, &stable) && stable == 2);
  CHECK(!buttons_changed(&f, 0, &stable) && stable == 2);
  CHECK(!buttons_changed(&f, 2, &stable) && stable == 2);                          // 抖动
  CHECK(!buttons_changed(&f, 6, &stable) && buttons_changed(&f, 6, &stable) && stable == 6);

  CHECK(clock_seconds(1000, 1798000000u) == 1798001000ull);
  CHECK(clock_seconds(5000, 0) == 0);
  CHECK(clock_seconds(0xFFFFFFFFu, 0xFFFFFFFFu) == 0);

  CHECK(temperature_decode(1u << 21 | 452) == 452 && temperature_decode(1u << 21 | 0xFCE) == -50);
  CHECK(temperature_decode(452) == INT32_MIN);
  CHECK(throttle_rows(0, 600, 16) == 0 && throttle_rows(0, 860, 16) == 1 && throttle_rows(4, 960, 16) == 7);
  CHECK(throttle_rows(16, 990, 16) == 16 && throttle_rows(5, 800, 16) == 5 && throttle_rows(5, 740, 16) == 4);
  printf("%d 项检查，%d 项失败\n", checks, failures);
  return failures != 0;
}
