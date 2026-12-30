// 启动和停止的交错。gcc -std=gnu11 -Wall -Wextra -Werror -fsanitize=address,undefined tests/turns-test.c Turns.c -o /tmp/t && /tmp/t
#include <stdio.h>
#include <string.h>
#include "../Turns.h"

static int failures;
#define CHECK(what) do { if (!(what)) { printf("FAILED line %d: %s\n", __LINE__, #what); failures++; } } while (0)

// 所有可能的交错：每个使用者依次启动、停止，重复几次；启动和停止各分成「开始」和「完成」两步，任何一步之后都可以换成另一个使用者。
// hardware 模拟真正的镜头，两边同时开着或者停掉别人的都算错
enum { users = 2, rounds = 2 };
struct user { uint8_t step, round, number; };       // step：0 要启动，1 启动中，2 使用中，3 停止中
struct state { struct turns t; struct user u[users]; int8_t hardware; };
static char owners[users];
static uint64_t states, finished;

static void explore(struct state s, int depth) {
  states++;
  bool any = false, done = true;
  for (int i = 0; i < users; i++) {
    struct state n = s;
    struct user *u = &n.u[i];
    if (u->round == rounds) continue;
    done = false;
    switch (u->step) {
    case 0: {
      const enum turn_answer a = turn_start(&n.t, &owners[i]);
      if (a == TURN_WAIT) { CHECK(!memcmp(&n.t, &s.t, sizeof(n.t))); continue; }
      if (a == TURN_NO) { u->round++; break; }      // 别人在用，放弃这一次
      CHECK(n.hardware == -1);                      // 旧的已经完全停下
      n.hardware = (int8_t)i;
      u->number = (uint8_t)n.t.number;
      u->step = 1;
      break;
    }
    case 1:
      // 第二轮的启动失败一次，之后别人要能继续
      if (u->round == 1 && i == 1) { n.hardware = -1; turn_started(&n.t, false); u->step = 0; u->round++; break; }
      turn_started(&n.t, true);
      CHECK(turn_running(&n.t, &owners[i], u->number) && !turn_running(&n.t, &owners[!i], u->number) && !turn_running(&n.t, &owners[i], u->number + 1u));
      u->step = 2;
      break;
    case 2:
      CHECK(s.hardware == i && turn_running(&s.t, &owners[i], u->number));
      CHECK(turn_stop(&n.t, &owners[!i], 0) == TURN_NO && turn_stop(&n.t, &owners[i], u->number + 1u) == TURN_NO);     // 别人的、过期的停止
      CHECK(turn_stop(&n.t, &owners[i], u->number) == TURN_GO);
      u->step = 3;
      break;
    default:
      CHECK(n.hardware == i);
      n.hardware = -1;
      turn_stopped(&n.t);
      CHECK(turn_stop(&n.t, &owners[i], 0) == TURN_NO);
      u->step = 0;
      u->round++;
    }
    any = true;
    explore(n, depth + 1);
  }
  if (done) { finished++; CHECK(s.hardware == -1 && s.t.phase == TURN_FREE); }
  CHECK(any || done);                               // 不能大家都在等
}

int main(void) {
  // 报告里的顺序：A 正在停止，B 来启动，然后 A 停完，B 再停
  struct turns t = {0};
  int a = 0, b = 0;
  CHECK(turn_start(&t, &a) == TURN_GO);
  CHECK(turn_start(&t, &b) == TURN_WAIT && turn_stop(&t, &a, 0) == TURN_WAIT);      // 启动到一半时来停止，要等启动结束
  turn_started(&t, true);
  CHECK(turn_start(&t, &b) == TURN_NO);
  const uint32_t first = t.number;
  CHECK(turn_stop(&t, &a, first) == TURN_GO && turn_start(&t, &b) == TURN_WAIT);
  turn_stopped(&t);
  CHECK(turn_start(&t, &b) == TURN_GO && t.number != first);
  turn_started(&t, true);
  CHECK(turn_stop(&t, &a, first) == TURN_NO && turn_stop(&t, &a, 0) == TURN_NO && turn_running(&t, &b, t.number));
  CHECK(turn_stop(&t, &b, 0) == TURN_GO);
  turn_stopped(&t);
  // 同一个使用者（插件的两个镜头共用一个连接）：旧编号的停止不能停掉新的
  CHECK(turn_start(&t, &b) == TURN_GO);
  turn_started(&t, true);
  CHECK(turn_stop(&t, &b, t.number - 1) == TURN_NO && turn_stop(&t, &b, t.number) == TURN_GO);
  turn_stopped(&t);
  t.number = UINT32_MAX;
  CHECK(turn_start(&t, &a) == TURN_GO && t.number == 1);

  // 停止之后插件还在读最后一张：那个缓冲区要等它归还，或者它的连接关闭。以前停止时就收回，正在读的画面会被下一次采集改写
  struct lease l = {0};
  CHECK(!lease_return(&l, &a, 0) && !lease_return(&l, NULL, 0));
  t = (struct turns){0};
  CHECK(turn_start(&t, &a) == TURN_GO);
  turn_started(&t, true);
  lease_give(&l, &a, t.number, 2);
  CHECK(turn_stop(&t, &a, t.number) == TURN_GO);
  turn_stopped(&t);
  CHECK(turn_start(&t, &b) == TURN_GO && l.number && l.buffer == 2);                  // 轮到了 b，但还不能动这个缓冲区
  CHECK(!lease_return(&l, &b, 0) && !lease_return(&l, &a, t.number) && l.number);     // 别人的、别的编号的都不算
  CHECK(lease_return(&l, &a, t.number - 1) && !l.number && !lease_return(&l, &a, t.number - 1));
  lease_give(&l, &b, t.number, 0);
  CHECK(lease_return(&l, &b, 0) && !l.number);                                        // 连接关闭

  explore((struct state){.hardware = -1}, 0);
  printf("%llu states, %llu complete orders\n", (unsigned long long)states, (unsigned long long)finished);
  puts(failures ? "FAILED" : "all checks passed");
  return failures != 0;
}
