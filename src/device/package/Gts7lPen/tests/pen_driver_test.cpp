// 整个 Gts7lPen.cpp 在模拟的内核和芯片上运行：芯片在运行中不再回答，关掉供电以后，下一次亮屏重新识别
#include "PenLogic.h"
#include "fake_kernel.h"
#include <sys/wait.h>
#include <unistd.h>

World world;
thread_continue_t started;
void *startedWith;
extern "C" void gts7l_pen_start(void);
extern "C" bool gts7l_pen_near(void);
static const char *running = "";
#define CHECK(x) do { if (!(x)) failed(__LINE__, #x); } while (0)
[[noreturn]] static void failed(int line, const char *what) {
  printf("%s：第 %d 行不成立：%s\n", running, line, what);
  for (size_t i = world.log.size() > 15 ? world.log.size() - 15 : 0; i < world.log.size(); i++) printf("    %s", world.log[i].c_str());
  fflush(stdout);
  _exit(1);
}

// ---- 平板 ----

constexpr uint32_t rail = 0x40a04;
constexpr uint64_t interruptLevel = 0xf100000 + 0x1000 * 136 + 4;
static struct { bool alive = true, working; unsigned starts, powered; } chip;   // alive：会回答；working：收到了开始工作的命令
static bool screenOff, writing;                  // writing：笔在写字，中断引脚一直是低的
static uint64_t dataSince;                       // 上一次熄屏或者亮屏以后，第一次把数据交给系统的时间
static uint64_t second = 1000;
extern "C" bool gts7l_display_blank(void) { return screenOff; }
static bool powered() { return world.supply[rail] & 1; }

static bool command(uint8_t value) {
  if (!powered() || !chip.alive) return false;
  if (value == PEN_COMMAND_START) { chip.working = true; chip.starts++; }
  if (value == PEN_COMMAND_STOP) chip.working = false;
  return true;
}
static bool answer(uint8_t *data, unsigned size) {
  memset(data, 0, size);
  if (!powered() || !chip.alive) return false;
  if (size == PEN_QUERY_SIZE) {
    static const uint8_t good[] = {0x0F, 0x5C, 0x21, 0x39, 0x95, 0x0F, 0xFF, 0x40, 0x5B, 0x45, 0x01, 63, 63, 255};
    memcpy(data + 16, good, sizeof good);
    return true;
  }
  if (!chip.working || !writing) return true;
  data[0] = 0x91; data[1] = 0x20; data[3] = 0x20; data[5] = 0xA1;
  return true;
}
static void line() { world.registers[interruptLevel] = !writing; }
static void draw(bool on) { writing = on; line(); }
static void turn(uint64_t when, bool off) { world.at(when, [off] { screenOff = off; dataSince = 0; }); }
static void nap(uint64_t when) { turn(when, true); turn(when + 2 * second, false); }   // 熄屏两秒再亮屏
static void run(uint64_t until) {
  world.command = command;
  world.read = answer;
  world.report = [](const uint8_t *report, size_t) { if (report[0] & 2 && !dataSince) dataSince = world.now; };
  world.end = until;
  line();
  gts7l_pen_start();
  try { started(startedWith, 0); } catch (Finished) {}
}

// ---- 用例 ----

static void normal() {
  world.at(3 * second, [] { draw(true); });
  world.at(5 * second, [] { CHECK(gts7l_pen_near()); draw(false); });
  nap(10 * second);
  world.at(14 * second, [] { draw(true); });
  run(20 * second);
  CHECK(world.now == 20 * second && gts7l_pen_near() && chip.starts == 2 && !world.logged("switching the supply off") && !world.logged("try "));
}
// 写字的时候芯片不再回答：一秒多以后关掉供电，光标和手掌过滤不留着；屏幕一直亮着时不重试
static void lost() {
  world.at(3 * second, [] { draw(true); });
  world.at(5 * second, [] { chip.alive = false; });
  world.at(9 * second, [] { CHECK(!powered() && !gts7l_pen_near()); chip.alive = true; });
  world.at(60 * second, [] { CHECK(!powered() && !world.logged("try ")); });
  nap(70 * second);
  run(80 * second);
  CHECK(powered() && gts7l_pen_near() && world.logged("works again") == 1 && dataSince && dataSince < 74 * second && world.busStarts == 1);
}
// 一直不回答：每次亮屏只试一次，几次以后不再试，供电始终关着
static void dead() {
  world.at(3 * second, [] { draw(true); });
  world.at(5 * second, [] { chip.alive = false; });
  for (uint64_t i = 1; i <= 20; i++) { nap(20 * second * i); world.at(20 * second * i + 10 * second, [i] { CHECK(!powered() && world.logged("still NOT usable") == std::min<uint64_t>(i, PEN_RESCUES)); }); }
  run(500 * second);
  CHECK(world.logged("not trying again") == 1 && world.now < 200 * second);       // 线程已经结束
}
// 第三次亮屏才活过来；一分钟以后又坏了，重新有五次机会
static void later() {
  world.at(3 * second, [] { draw(true); });
  world.at(5 * second, [] { chip.alive = false; });
  for (uint64_t i = 1; i <= 3; i++) nap(20 * second * i);
  world.at(59 * second, [] { chip.alive = true; });
  world.at(150 * second, [] { CHECK(powered() && gts7l_pen_near()); chip.alive = false; });
  for (uint64_t i = 1; i <= 8; i++) nap(150 * second + 20 * second * i);
  run(400 * second);
  CHECK(world.logged("works again") == 1 && world.logged("still NOT usable") == 2 + PEN_RESCUES && !powered());
}
// 救活以后马上又坏，反复这样：也有限次
static void flaky() {
  world.at(3 * second, [] { draw(true); });
  for (uint64_t i = 0; i < 20; i++) {
    world.at(5 * second + 20 * second * i, [] { chip.alive = false; });
    world.at(15 * second + 20 * second * i, [] { chip.alive = true; });
    nap(20 * second * (i + 1));
  }
  run(500 * second);
  CHECK(world.logged("works again") == PEN_RESCUES && !powered());
}
// 重试的途中又熄屏：救活以后照样停下
static void darkAgain() {
  world.at(3 * second, [] { draw(true); });
  world.at(5 * second, [] { chip.alive = false; });
  world.at(9 * second, [] { chip.alive = true; });
  nap(20 * second);
  turn(22 * second + 250, true);
  run(40 * second);
  CHECK(world.logged("works again") == 1 && !chip.working && !gts7l_pen_near());
}
// 关供电没有得到确认：下一次停下时仍然会去关
static void notConfirmed() {
  world.at(3 * second, [] { draw(true); });
  world.at(5 * second, [] { chip.alive = false; world.supplyRefuses = true; });
  world.at(15 * second, [] { CHECK(powered()); world.supplyRefuses = false; });
  nap(20 * second);
  run(40 * second);
  CHECK(world.logged("NOT confirmed") == 1 && !powered());
}

int main() {
  static const struct { const char *name; void (*body)(); } cases[] = {{"正常", normal}, {"写字时不再回答", lost}, {"一直不回答", dead}, {"第三次才活", later},
    {"反复坏", flaky}, {"重试途中熄屏", darkAgain}, {"关供电没有确认", notConfirmed}};
  int bad = 0;
  for (const auto &c : cases) {                  // 驱动的状态是全局变量，每个用例用一个新的进程
    fflush(stdout);
    const pid_t child = fork();
    if (!child) { running = c.name; c.body(); fflush(stdout); _exit(0); }
    int status = 0;
    waitpid(child, &status, 0);
    if (status) { bad++; printf("%s 没有通过\n", c.name); }
  }
  if (!bad) puts("Gts7lPen 通过");
  return bad != 0;
}
