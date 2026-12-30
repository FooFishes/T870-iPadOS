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

// 期限到了以后每 100 毫秒看一次。synced、stops、broken 是同步返回、闪存静下来、闪存停下的时刻
static uint64_t settledAt;
static enum shutdown_settled settle(uint64_t synced, uint64_t stops, uint64_t broken) {
  struct shutdown_settle s;
  shutdown_settle_begin(&s, 5000000, 7);
  for (uint64_t t = 100;; t += 100) {
    enum shutdown_settled state = shutdown_settle(&s, 5000000 + t, 7 + (t < stops ? t : stops), t < stops ? 4 : 0, t >= synced, t < broken);
    if (state != SHUTDOWN_WAIT) { settledAt = t; return state; }
    if (t > 100000) return state;
  }
}

static enum shutdown_volumes volumes(const int n[5]) {
  struct shutdown_count c;
  shutdown_count_begin(&c);
  for (int i = 0; i < n[0]; i++) shutdown_count_add(&c, 100u + (unsigned)i);
  for (int i = 0; i < n[1]; i++) shutdown_count_released(&c, 100u + (unsigned)i);
  c.listed = n[2];
  c.total = (unsigned)n[3];
  c.writable = (unsigned)n[4];
  return shutdown_volumes(&c);
}

int main(void) {
  const uint64_t ever = UINT64_MAX;
  CHECK(settle(200, 0, ever) == SHUTDOWN_IDLE && settledAt == 1100);        // 同步返回，之后安静 1 秒
  CHECK(settle(8000, 0, ever) == SHUTDOWN_IDLE && settledAt == 8900);       // 闪存一直安静，但同步还没有返回
  CHECK(settle(200, 9000, ever) == SHUTDOWN_IDLE && settledAt == 10000);
  CHECK(settle(ever, 0, ever) == SHUTDOWN_NOT_SYNCED && settledAt == SHUTDOWN_SETTLE_MS); // 同步的线程没有起来，或者停住了
  CHECK(settle(200, ever, ever) == SHUTDOWN_STILL_BUSY && settledAt == SHUTDOWN_SETTLE_MS);
  CHECK(settle(ever, ever, 3000) == SHUTDOWN_NO_STORAGE && settledAt == 3000);
  // 只有闪存还在工作、电池也不急时才多等几轮
  CHECK(shutdown_wait_more(SHUTDOWN_NOT_SYNCED, 1, false) && shutdown_wait_more(SHUTDOWN_STILL_BUSY, SHUTDOWN_ROUNDS - 1, false));
  CHECK(!shutdown_wait_more(SHUTDOWN_STILL_BUSY, SHUTDOWN_ROUNDS, false) && !shutdown_wait_more(SHUTDOWN_STILL_BUSY, 1, true));
  CHECK(!shutdown_wait_more(SHUTDOWN_IDLE, 1, false) && !shutdown_wait_more(SHUTDOWN_NO_STORAGE, 1, false));
  // 依次是：之前可写的、报告卸载成功的、列表里剩下的、遍历到的、其中可写的
  #define VOLUMES(...) volumes((const int[5]){__VA_ARGS__})
  CHECK(VOLUMES(1, 1, 3, 3, 0) == SHUTDOWN_UNMOUNTED && VOLUMES(2, 2, 3, 3, 0) == SHUTDOWN_UNMOUNTED);
  CHECK(VOLUMES(SHUTDOWN_VOLUMES, SHUTDOWN_VOLUMES, 3, 3, 0) == SHUTDOWN_UNMOUNTED);
  CHECK(VOLUMES(SHUTDOWN_VOLUMES + 1, SHUTDOWN_VOLUMES + 1, 3, 3, 0) == SHUTDOWN_UNKNOWN);   // 记不下那么多
  CHECK(VOLUMES(2, 1, 3, 3, 0) == SHUTDOWN_UNKNOWN);
  CHECK(VOLUMES(1, 1, -1, 3, 0) == SHUTDOWN_UNKNOWN);  // 内核没有报告最后一轮做完
  struct shutdown_count two;                           // 同一个卷报告两次，另一个没有报告；再加上不认识的卷
  shutdown_count_begin(&two);
  CHECK(two.listed < 0);
  shutdown_count_add(&two, 7); shutdown_count_add(&two, 8);
  shutdown_count_released(&two, 7); shutdown_count_released(&two, 7); shutdown_count_released(&two, 9);
  two.listed = 3; two.total = 3;
  CHECK(shutdown_volumes(&two) == SHUTDOWN_UNKNOWN);
  shutdown_count_released(&two, 8);
  CHECK(shutdown_volumes(&two) == SHUTDOWN_UNMOUNTED);
  CHECK(VOLUMES(1, 0, 4, 4, 1) == SHUTDOWN_MOUNTED && VOLUMES(0, 0, 0, 1, 1) == SHUTDOWN_MOUNTED && VOLUMES(1, 1, 4, 4, 1) == SHUTDOWN_MOUNTED);
  CHECK(VOLUMES(1, 1, 0, 0, 0) == SHUTDOWN_UNKNOWN && VOLUMES(0, 0, 3, 3, 0) == SHUTDOWN_UNKNOWN);   // 遍历没有数到东西
  CHECK(VOLUMES(1, 0, 4, 3, 0) == SHUTDOWN_UNKNOWN);   // 数据卷正停在卸载里，遍历跳过了它
  CHECK(VOLUMES(1, 0, 3, 3, 0) == SHUTDOWN_UNKNOWN);   // 不见了，但是没有报告成功
  CHECK(VOLUMES(1, 1, 3, 1, 0) == SHUTDOWN_UNKNOWN);   // 遍历只到 devfs 就结束了
  CHECK(VOLUMES(1, 1, 1, 2, 0) == SHUTDOWN_UNKNOWN);   // 最后一轮以后又多出来一个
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
