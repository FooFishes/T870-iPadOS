// ShutdownLogic 的电脑端测试。编译运行：
//   clang -std=c11 -Wall -Wextra -Werror -I.. shutdown_test.c ../ShutdownLogic.c -o /tmp/t && /tmp/t
#include "ShutdownLogic.h"
#include <stdio.h>

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("失败 %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)

enum { LIMIT = 45000 };
// 每秒看一次，返回收尾的时刻；stops 是进展停下的时刻，broken 是闪存停下的时刻
static uint64_t finish(uint32_t limit, uint64_t stops, uint64_t broken) {
  struct shutdown_watch w;
  shutdown_watch_begin(&w, 1000000, limit, 7);
  for (uint64_t t = 1000; t <= 200000; t += 1000)
    if (shutdown_watch_expired(&w, 1000000 + t, 7 + (t < stops ? t : stops), t < broken)) return t;
  return 0;
}

int main(void) {
  const uint64_t never = UINT64_MAX;
  CHECK(finish(LIMIT, 3000, never) == LIMIT);                    // 早就停住了，到期限收尾
  CHECK(finish(LIMIT, 44000, never) == 49000);                   // 刚刚还有进展，等它静下来
  CHECK(finish(LIMIT, 50000, never) == 55000);
  CHECK(finish(LIMIT, never, never) == LIMIT + SHUTDOWN_EXTRA_MS); // 一直有动静，也不能无限等
  CHECK(finish(LIMIT, never, 10000) == LIMIT);                   // 闪存已经停下，过了期限就不再等
  CHECK(finish(LIMIT, never, 50000) == 50000);
  CHECK(finish(0, 3000, never) == 0 && finish(0, 3000, 5000) == 0); // 没有期限
  CHECK(!shutdown_restarts(false, 0) && !shutdown_restarts(false, 8)); // 不知道时关机
  CHECK(shutdown_restarts(true, 0) && !shutdown_restarts(true, 8) && !shutdown_restarts(true, 0x408) && shutdown_restarts(true, 0x400));
  printf("%s：%d 项检查，%d 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
