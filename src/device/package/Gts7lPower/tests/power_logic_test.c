// 运行：run.sh
#include "PowerLogic.h"
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("%d: %s\n", __LINE__, #x); } } while (0)

// ---- 时钟：前 broken 次读失败，之后每次的读数依次取自 values ----
struct fake_clock { int broken; const uint32_t *values; int reads; };
static bool read_clock(void *context, uint32_t *counter) {
  struct fake_clock *c = context;
  const int i = c->reads++;
  if (i < c->broken) return false;
  *counter = c->values[i - c->broken];
  return true;
}

// ---- 电源芯片：第 fail_from 次起连续 fails 次访问失败，用来在每一步上各试一次 ----
static struct { uint8_t registers[256]; int accesses, fail_from, fails; bool fail_reads, fail_writes, lost_enable; char order[256]; int written; } chip;
static bool broken(bool wanted) {
  const int i = chip.accesses++;
  return wanted && i >= chip.fail_from && i < chip.fail_from + chip.fails;
}
static bool read_pon(uint8_t at, uint32_t *value) {
  if (broken(chip.fail_reads)) return false;
  *value = chip.registers[at];
  return true;
}
static void write_pon(uint8_t at, uint32_t value) {
  // 只准写这三个寄存器，而且只能是这几种值
  CHECK(at == PON_CONTROL ? value == 4 : at == PON_ENABLE ? value == 0x80 || value == 0 : at == PON_SPARE && value == 0);
  if (at == PON_CONTROL) CHECK(!(chip.registers[PON_ENABLE] & PON_ENABLED));          // 关闭时才能改类型
  if (broken(chip.fail_writes) || (chip.lost_enable && at == PON_ENABLE && value & PON_ENABLED)) return;
  chip.registers[at] = (uint8_t)value;
  if (chip.written < (int)sizeof chip.order - 1) chip.order[chip.written++] = at == PON_CONTROL ? 't' : at == PON_SPARE ? 'm' : value ? 'E' : 'd';
}
static void wait_pon(unsigned microseconds) { if (microseconds == 500 && chip.written < (int)sizeof chip.order - 1) chip.order[chip.written++] = 'w'; }
static const struct pon port = {read_pon, write_pon, wait_pon};

static enum pon_result cut(int fail_from, int fails, bool reads, bool writes) {
  memset(&chip, 0, sizeof chip);
  chip.registers[PON_CONTROL] = 7;
  chip.registers[PON_ENABLE] = 0x80;
  chip.registers[PON_SPARE] = 2;
  chip.fail_from = fail_from; chip.fails = fails; chip.fail_reads = reads; chip.fail_writes = writes;
  return pon_cut_power(&port);
}

// ---- 收回 ----
static struct lease shared;
static int owner, clashes;
static void *borrow(void *unused) {
  while (lease_enter(&shared)) {
    if (__atomic_exchange_n(&owner, 1, __ATOMIC_SEQ_CST)) __atomic_add_fetch(&clashes, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&owner, 0, __ATOMIC_SEQ_CST);
    lease_leave(&shared);
  }
  return unused;
}

// 每 10 秒一次有效的读数
static uint32_t second;
static void track(struct battery_tracker *t, struct battery_state *s, bool connected) { battery_track(t, s, connected, second += 10); }

int main(void) {
  struct battery_state s;
  CHECK(battery_decode(0x5380, 0x1C80, 0xC800, 0x0100, 12345, &s));
  CHECK(s.percent == 84 && s.millivolts == 4000 && s.milliamps == 200 && s.tenths == 285 && s.cycles == 123);
  CHECK(battery_decode(0x6440, 0xFB00, 0xC800, 0xFF00, 0, &s) && s.percent == 100 && s.milliamps == -200 && s.tenths == -50);
  CHECK(battery_decode(0x0010, 0x1900, 0xA000, 0, 0, &s) && s.percent == 1);      // 从不报 0
  CHECK(!battery_decode(0, 0, 0, 0, 0, &s));                                       // 总线没有数据
  CHECK(!battery_decode(0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, &s));
  CHECK(!battery_decode(0x3200, 0x7000, 0xC800, 0, 0, &s));                        // 112 度

  // 接电但净放电 400 mA：开始时当作在充电，连续三次才改口。零附近的波动不算
  {
    struct battery_tracker t = {0};
    s = (struct battery_state){.percent = 60, .raw = 60 << 8, .millivolts = 3900, .milliamps = -400};
    track(&t, &s, true); CHECK(t.charging);
    track(&t, &s, true); CHECK(t.charging);
    track(&t, &s, true); CHECK(!t.charging && s.percent == 60);
    s.milliamps = 40;
    for (int i = 0; i < 10; i++) { track(&t, &s, true); CHECK(!t.charging); }
    s.milliamps = 900;
    track(&t, &s, true); track(&t, &s, true); CHECK(!t.charging);
    track(&t, &s, true); CHECK(t.charging);
    for (int i = 0; i < 12; i++) { s.milliamps = i % 3 ? -400 : 0; track(&t, &s, true); CHECK(t.charging); }
    track(&t, &s, false); CHECK(!t.charging && !t.connected);
    s.milliamps = 900;
    for (int i = 0; i < 5; i++) { track(&t, &s, false); CHECK(!t.charging); }  // 没有接电时无论电流多少都不算
  }
  // 电量耗尽后系统两分钟没有关机，才由内核来关。中途恢复要重新计时
  {
    struct battery_guard g = {0};
    CHECK(!battery_must_stop(&g, 1, 1000, false) && !battery_must_stop(&g, 0, 2000, false) && !battery_must_stop(&g, 0, 2119, false));
    CHECK(!battery_must_stop(&g, 1, 2125, false) && !battery_must_stop(&g, 0, 2130, false) && !battery_must_stop(&g, 0, 2249, false));
    // 请求没有起作用时每 30 秒再来一次；系统已经在关机时不插手
    CHECK(battery_must_stop(&g, 0, 2250, false) && !battery_must_stop(&g, 0, 2260, false) && !battery_must_stop(&g, 0, 2279, false));
    CHECK(battery_must_stop(&g, 0, 2280, false) && !battery_must_stop(&g, 0, 2310, true) && battery_must_stop(&g, 0, 2320, false));
    // 恢复以后第二次耗尽，也要能关机
    CHECK(!battery_must_stop(&g, 45, 2330, false) && !battery_must_stop(&g, 0, 9000, false) && !battery_must_stop(&g, 0, 9119, false) && battery_must_stop(&g, 0, 9120, false));
    // 连续十分钟都是 0，每 10 秒读一次：第 120 秒开始，每 30 秒一次
    struct battery_guard h = {0};
    unsigned requests = 0;
    for (uint32_t second = 0; second <= 600; second += 10) requests += battery_must_stop(&h, 0, second, false);
    CHECK(requests == 17);
  }
  // 关机停住时电池还撑不撑得住
  {
    const struct battery_state low = {.percent = 2, .milliamps = -500}, held = {.percent = 1, .milliamps = 0}, full = {.percent = 3, .milliamps = -2000};
    CHECK(battery_supply(&low, false, 0) == SUPPLY_ENDING && battery_supply(&low, false, SUPPLY_OLD) == SUPPLY_ENDING && battery_supply(&full, false, 5) == SUPPLY_FINE);
    CHECK(battery_supply(&low, true, 5) == SUPPLY_ENDING && battery_supply(&held, true, 5) == SUPPLY_FINE && battery_supply(&held, false, 5) == SUPPLY_ENDING);
    CHECK(battery_supply(&low, false, -1) == SUPPLY_UNKNOWN && battery_supply(&full, true, SUPPLY_OLD + 1) == SUPPLY_UNKNOWN);
    CHECK(battery_supply(&low, false, SUPPLY_OLD + 1) == SUPPLY_ENDING && battery_supply(&held, true, SUPPLY_OLD + 1) == SUPPLY_ENDING);     // 但那时快没电，现在就更少      // 读不到时不能用旧的数值
  }
  // 模拟器用的放电过程：每步变 1%，中间接电三步，最后停在 0
  {
    int last = 22, lowest = 21;
    unsigned plugged = 0;
    for (unsigned step = 0; step < 60; step++) {
      bool connected;
      battery_script(step, &s, &connected);
      CHECK(s.percent == last + (connected ? 1 : last ? -1 : 0) || (connected && !plugged && s.percent == last - 1));
      plugged += connected; last = s.percent;
      if (last < lowest) lowest = last;
    }
    CHECK(plugged == 3 && last == 0 && lowest == 0);
  }
  // 充电芯片：平板在 TWRP 里充满以后读出的真实数值，三星的驱动同时报告 3000 mA、3150 mA 和 4380 mV
  {
    uint8_t chip[CHARGER_COUNT] = {0xdf, 0xe0, 0x38, 0x00, 0xff, 0x14, 0x38, 0x7f, 0x9f, 0x16, 0x6f, 0xec, 0x34, 0x02, 0xf7, 0x7b, 0x00, 0x68};
    uint8_t port[PORT_COUNT] = {0x27, 0x05, 0x82, 0x00, 0xb1, 0x09, 0x3f, 0x57};
    struct charger_state c;
    charger_decode(chip, port, &c);
    CHECK(c.connected && !c.enabled && c.watchdog && !c.expired && c.phase == 8 && c.input == 3000 && c.charge == 3150 && c.cutoff == 4380 && c.offered == 3000);
    chip[5] = 0x05; chip[2] = 0x3b; chip[14] = 0x93;                           // 充电打开，看门狗到期，输入 500 mA
    charger_decode(chip, port, &c);
    CHECK(c.enabled && !c.watchdog && c.expired && c.input == 500);
    // 接口声明的电流和数据线的类型，取大的
    static const struct { uint8_t line, pins; int offered; } sources[] = {
        {0x81, 0x91, 500}, {0x81, 0xa1, 1500}, {0x82, 0x91, 1500}, {0x83, 0x91, 1500}, {0x83, 0xb1, 3000}, {0x8b, 0x91, 2000}, {0x93, 0x91, 500}, {0xb3, 0x91, 3000}, {0x80, 0x00, 500}, {0x81, 0xb2, 500}};
    for (unsigned i = 0; i < sizeof sources / sizeof *sources; i++) {
      port[2] = sources[i].line; port[4] = sources[i].pins;
      charger_decode(chip, port, &c); CHECK(c.offered == sources[i].offered);
    }
    chip[0] = 0; charger_decode(chip, port, &c); CHECK(!c.connected && !c.offered);
  }
  // 怎样充电
  {
    struct charge_plan plan = {.band = CHARGE_NORMAL};
    struct charger_state source = {.connected = true, .offered = 3000, .phase = 1};
    struct battery_state b = {.percent = 50, .tenths = 250, .cycles = 50};
    // 温度来回走一遍，每段的电流和截止电压；在边上要多走 2 度才回去
    static const struct { int tenths, charge, cutoff; } walk[] = {
        {250, 3150, 4380}, {419, 3150, 4380}, {420, 2750, 4150}, {401, 2750, 4150}, {400, 3150, 4380}, {499, 2750, 4150}, {500, 0, 4150}, {481, 0, 4150}, {480, 2750, 4150},
        {600, 0, 4150}, {300, 3150, 4380}, {151, 3150, 4380}, {150, 1850, 4150}, {169, 1850, 4150}, {170, 3150, 4380}, {50, 750, 4150}, {69, 750, 4150}, {70, 1850, 4150},
        {0, 0, 4150}, {19, 0, 4150}, {20, 750, 4150}, {-50, 0, 4150}, {200, 3150, 4380}, {-50, 0, 4150}, {550, 0, 4150}, {-10, 0, 4150}, {430, 2750, 4150}, {100, 1850, 4150}};
    for (unsigned i = 0; i < sizeof walk / sizeof *walk; i++) {
      b.tenths = walk[i].tenths; charge_update(&plan, &source, &b);
      CHECK(plan.charge == walk[i].charge && plan.on == (walk[i].charge > 0) && plan.cutoff == walk[i].cutoff && plan.input == 3000);
    }
    b.tenths = 250; charge_update(&plan, &source, &b);
    static const struct { int cycles, cutoff; } ages[] = {{299, 4380}, {300, 4360}, {400, 4340}, {699, 4340}, {700, 4320}, {1000, 4270}, {3000, 4270}};
    for (unsigned i = 0; i < sizeof ages / sizeof *ages; i++) { b.cycles = ages[i].cycles; charge_update(&plan, &source, &b); CHECK(plan.cutoff == ages[i].cutoff); }
    b.cycles = 50;
    // 充满以后停下，低于 98% 再充；拔掉重新算
    b.percent = 100; source.phase = 3; charge_update(&plan, &source, &b); CHECK(plan.on);
    source.phase = 4; charge_update(&plan, &source, &b); CHECK(!plan.on && plan.full);
    source.phase = 8; b.percent = 98; charge_update(&plan, &source, &b); CHECK(!plan.on && plan.full);
    b.percent = 97; charge_update(&plan, &source, &b); CHECK(plan.on && !plan.full);
    b.percent = 100; source.phase = 4; charge_update(&plan, &source, &b); CHECK(plan.full);
    source.connected = false; source.offered = 0; charge_update(&plan, &source, &b); CHECK(!plan.on && !plan.full && plan.input == 500);

    // 写进芯片以后，读出来的就是想要的；再算一次只剩看门狗。任何时候都是先放好限制再开始，先停下再改限制
    const uint8_t real[CHARGER_COUNT] = {0xdf, 0xe0, 0x38, 0x00, 0xff, 0x14, 0x38, 0x7f, 0x9f, 0x16, 0x6f, 0xec, 0x34, 0x02, 0xf7, 0x7b, 0x00, 0x68}, none[PORT_COUNT] = {0};
    static const uint8_t modes[] = {0x00, 0x04, 0x05, 0x14, 0x15};
    for (unsigned m = 0; m < sizeof modes; m++)
      for (int tenths = -20; tenths <= 520; tenths += 45)
        for (int offered = 500; offered <= 3000; offered += 500) {
          uint8_t chip[CHARGER_COUNT];
          struct charge_write w[CHARGE_WRITES];
          struct charger_state c;
          memcpy(chip, real, sizeof chip); chip[5] = modes[m]; chip[11] = 0xa0; chip[14] = 0x13;
          plan = (struct charge_plan){.band = CHARGE_NORMAL};
          source = (struct charger_state){.connected = true, .offered = offered, .phase = 1};
          b = (struct battery_state){.percent = 50, .tenths = tenths, .cycles = 50};
          charge_update(&plan, &source, &b);
          unsigned count = charge_writes(&plan, chip, w), power = 99, last = 0;
          CHECK(count && count <= CHARGE_WRITES && w[0].at == 0xBD && w[0].value == 0x0C && w[count - 1].at == 0xBD && w[count - 1].value == 1);
          for (unsigned i = 0; i < count; i++) {
            CHECK(!(w[i].value & ~w[i].mask));
            uint8_t *at = &chip[w[i].at - CHARGER_FIRST]; *at = (uint8_t)((*at & ~w[i].mask) | w[i].value);
            if (w[i].at == 0xB7) power = i; else if (w[i].at != 0xBD) last = i;
          }
          if (power != 99) CHECK(plan.on ? power > last : power == 1);
          charger_decode(chip, none, &c);
          CHECK(c.enabled == plan.on && c.watchdog && c.input == plan.input && c.cutoff == plan.cutoff && (!plan.on || c.charge == plan.charge));
          CHECK(!((chip[7] ^ real[7]) & 0xC0) && !((chip[14] ^ 0x13) & 0x80));       // 别的位不变
          CHECK(charge_writes(&plan, chip, w) == 1 && w[0].at == 0xBD && w[0].mask == 3);
        }
    // 正在往外供电，或者没有见过的用途：一个也不写
    for (uint8_t mode = 0; mode < 16; mode++) {
      uint8_t chip[CHARGER_COUNT];
      struct charge_write w[CHARGE_WRITES];
      memcpy(chip, real, sizeof chip); chip[5] = (uint8_t)(0x10 | mode);
      CHECK(!charge_writes(&plan, chip, w) == (mode != 0 && mode != 4 && mode != 5));
    }
  }
  // 中间很久没有读到：隔开的读数不算连续
  {
    struct battery_tracker t = {0};
    s = (struct battery_state){.percent = 60, .raw = 60 << 8, .millivolts = 3900, .milliamps = -400};
    for (int i = 0; i < 6; i++) { track(&t, &s, true); second += 600; CHECK(t.charging); }
    second -= 600;
    track(&t, &s, true); track(&t, &s, true); CHECK(!t.charging);
    t = (struct battery_tracker){0};
    for (int i = 0; i < 6; i++) {
      s = (struct battery_state){.percent = 1, .raw = 100, .millivolts = 3400, .milliamps = -500};
      track(&t, &s, false); second += 60; CHECK(s.percent == 1);
    }
    for (int i = 0; i < 3; i++) { second += 20; track(&t, &s, false); }   // 漏掉一两次不要紧
    CHECK(s.percent == 0);
  }
  // 电量耗尽：读数接近 0 并且电压低，连续三次，正在放电。取整后的 1% 不能当作依据
  {
    static const struct { int raw, millivolts, milliamps; bool empty; } cases[] = {
        {100, 3400, -500, true}, {100, 3600, -500, false}, {300, 3400, -500, false}, {5000, 3150, -500, true}, {100, 3400, 300, false}, {0, 3479, -1, true}, {0, 3480, -1, false}};
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
      struct battery_tracker t = {0};
      for (int n = 1; n <= 5; n++) {
        s = (struct battery_state){.percent = cases[i].raw < 384 ? 1 : 20, .raw = cases[i].raw, .millivolts = cases[i].millivolts, .milliamps = cases[i].milliamps};
        track(&t, &s, false);
        CHECK((s.percent == 0) == (cases[i].empty && n >= 3));
      }
      s = (struct battery_state){.percent = 1, .raw = 100, .millivolts = 3600, .milliamps = 1500};
      track(&t, &s, true); CHECK(s.percent == 1);
    }
  }

  struct button_filter f = {0};
  uint8_t stable = 9;
  CHECK(!buttons_changed(&f, 0, &stable) && stable == 0);
  CHECK(!buttons_changed(&f, 2, &stable) && stable == 0);                          // 第一次读到
  CHECK(buttons_changed(&f, 2, &stable) && stable == 2);
  CHECK(!buttons_changed(&f, 2, &stable) && stable == 2);
  CHECK(!buttons_changed(&f, 0, &stable) && stable == 2);
  CHECK(!buttons_changed(&f, 2, &stable) && stable == 2);                          // 抖动
  CHECK(!buttons_changed(&f, 6, &stable) && buttons_changed(&f, 6, &stable) && stable == 6);

  // 偶尔读不到时保持原样，连续半秒读不到当作松开，读到以后恢复
  for (int i = 0; i < BUTTON_MISSES - 1; i++) CHECK(!buttons_missed(&f, &stable) && stable == 6);
  CHECK(!buttons_changed(&f, 6, &stable) && stable == 6);
  for (int i = 0; i < BUTTON_MISSES - 1; i++) CHECK(!buttons_missed(&f, &stable));
  CHECK(buttons_missed(&f, &stable) && stable == 0);
  for (int i = 0; i < 1000; i++) CHECK(!buttons_missed(&f, &stable) && stable == 0);
  CHECK(!buttons_changed(&f, 2, &stable) && buttons_changed(&f, 2, &stable) && stable == 2);

  // 时钟：一次都没有读到时不能拿初始值当读数
  {
    static const uint32_t steady[] = {700, 700}, moving[] = {700, 701, 701, 702, 703, 703}, never[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    uint32_t counter = 12345;
    struct fake_clock c = {.broken = 100};
    CHECK(!clock_counter(read_clock, &c, &counter) && counter == 12345 && c.reads == 5);
    c = (struct fake_clock){.broken = 1, .values = steady};
    CHECK(clock_counter(read_clock, &c, &counter) && counter == 700 && c.reads == 3);
    c = (struct fake_clock){.values = moving};
    CHECK(clock_counter(read_clock, &c, &counter) && counter == 703);
    c = (struct fake_clock){.values = never};
    CHECK(!clock_counter(read_clock, &c, &counter) && c.reads == 10);
  }
  CHECK(clock_seconds(1000, 1798000000u) == 1798001000ull);
  CHECK(clock_seconds(5000, 0) == 0);
  CHECK(clock_seconds(0xFFFFFFFFu, 0xFFFFFFFFu) == 0);

  CHECK(temperature_decode(1u << 21 | 452) == 452 && temperature_decode(1u << 21 | 0xFCE) == -50);
  CHECK(temperature_decode(452) == INT32_MIN);
  CHECK(throttle_rows(0, 600, 16) == 0 && throttle_rows(0, 860, 16) == 1 && throttle_rows(4, 960, 16) == 7);
  CHECK(throttle_rows(16, 990, 16) == 16 && throttle_rows(5, 800, 16) == 5 && throttle_rows(5, 740, 16) == 4);

  // 温控：图形核心热、处理器不热时也要降；处理器一直读不到时先降一半，期间不恢复，读到以后逐档恢复
  {
    struct throttle t = {0};
    for (int i = 1; i <= 3; i++) CHECK(throttle_step(&t, 680, 980, 500, 16) == 3 * i);
    CHECK(throttle_step(&t, 680, 800, 500, 16) == 9 && throttle_step(&t, 680, 740, 500, 16) == 8);
    CHECK(throttle_step(&t, INT32_MIN, 500, 500, 16) == 8 && throttle_step(&t, INT32_MIN, 960, 500, 16) == 11);
    t = (struct throttle){0};
    for (int i = 1; i <= 10; i++) CHECK(throttle_step(&t, INT32_MIN, INT32_MIN, INT32_MIN, 16) == (i < THROTTLE_BLIND ? 0 : 8));
    CHECK(throttle_step(&t, 500, INT32_MIN, 400, 16) == 7 && throttle_step(&t, 500, 480, 400, 16) == 6);
    CHECK(throttle_step(&t, INT32_MIN, 480, 400, 16) == 6);                           // 只有一次读不到
    t = (struct throttle){0};
    for (int i = 0; i < 100; i++) CHECK(throttle_step(&t, 480, INT32_MIN, 450, 16) == 0);
    // 图形核心先降自己：85 度以上降，中间不变，读不到不变，凉了恢复；降不了时一直是 0
    struct throttle g = {0};
    CHECK(throttle_gpu(&g, 800, 6) == 0 && throttle_gpu(&g, 860, 6) == 1 && throttle_gpu(&g, 960, 6) == 4 && throttle_gpu(&g, 960, 6) == 6);
    CHECK(throttle_gpu(&g, 960, 6) == 6 && throttle_gpu(&g, 800, 6) == 6 && throttle_gpu(&g, INT32_MIN, 6) == 6 && throttle_gpu(&g, 740, 6) == 5);
    CHECK(throttle_gpu(&g, 960, 0) == 0 && throttle_gpu(&g, INT32_MIN, 0) == 0 && g.rows == 0 && g.blind == 0);
  }
  // 采样时刻：正常时间隔不变，耽误了就跳过，不会连着补
  CHECK(next_tick(1000, 1003, 1000) == 2000 && next_tick(1000, 1999, 1000) == 2000 && next_tick(1000, 2000, 1000) == 3000 && next_tick(1000, 6400, 1000) == 7000);

  // 状态记录：按顺序写出，放满时丢最旧的并计数，写的期间被挤掉的不算丢
  {
    static struct health_ring ring;
    static struct health_sample out[HEALTH_SAMPLES];
    struct health_sample one = {0};
    uint64_t from;
    CHECK(health_peek(&ring, out, HEALTH_SAMPLES, &from) == 0);
    for (one.second = 0; one.second < 10; one.second++) health_push(&ring, &one);
    CHECK(health_peek(&ring, out, 4, &from) == 4 && from == 0 && out[0].second == 0 && out[3].second == 3);
    CHECK(health_peek(&ring, out, HEALTH_SAMPLES, &from) == 10);                      // 没有写成时不会少
    health_written(&ring, 0, 4);
    CHECK(health_peek(&ring, out, HEALTH_SAMPLES, &from) == 6 && from == 4 && out[0].second == 4 && out[5].second == 9 && !ring.lost);
    for (; one.second < 10 + HEALTH_SAMPLES; one.second++) health_push(&ring, &one);  // 写盘很慢，又来了 64 条
    CHECK(ring.lost == 6);
    health_written(&ring, 4, 6);
    CHECK(ring.lost == 0 && health_peek(&ring, out, HEALTH_SAMPLES, &from) == HEALTH_SAMPLES && from == 10 && out[0].second == 10);
    for (; one.second < 200; one.second++) health_push(&ring, &one);
    CHECK(ring.lost == 200 - 10 - HEALTH_SAMPLES);
    health_written(&ring, 10, HEALTH_SAMPLES);
    CHECK(ring.lost == 200 - 10 - 2 * HEALTH_SAMPLES);                               // 刚写好的 64 条不算
    CHECK(health_peek(&ring, out, HEALTH_SAMPLES, &from) == HEALTH_SAMPLES && out[HEALTH_SAMPLES - 1].second == 199);
    health_written(&ring, from, HEALTH_SAMPLES);
    CHECK(health_peek(&ring, out, HEALTH_SAMPLES, &from) == 0 && ring.first == ring.next);
  }

  // 收回：关上以后等到 idle，对方就再也不会用
  for (int i = 0; i < 200; i++) {
    pthread_t thread;
    shared = (struct lease){0};
    CHECK(pthread_create(&thread, NULL, borrow, NULL) == 0);
    for (volatile int n = 0; n < i * 50; n++) {}
    lease_close(&shared);
    while (!lease_idle(&shared)) {}
    CHECK(!__atomic_exchange_n(&owner, 1, __ATOMIC_SEQ_CST));
    CHECK(!lease_enter(&shared) && lease_idle(&shared));
    pthread_join(thread, NULL);
    __atomic_store_n(&owner, 0, __ATOMIC_SEQ_CST);
  }
  CHECK(clashes == 0);

  // 关机：全部成功时的步骤和真机上验证过的一样
  CHECK(cut(0, 0, false, false) == PON_CUTS && !strcmp(chip.order, "dwtE") && chip.registers[PON_CONTROL] == 4 && chip.registers[PON_ENABLE] == 0x80);
  const int steps = chip.accesses;
  uint32_t before;
  CHECK(pon_forget_recovery(&port, &before) == PON_MARK_CLEARED && before == 2 && chip.registers[PON_SPARE] == 0 && !strcmp(chip.order, "dwtEm"));
  // 每一步上失败一次、几次、一直失败，读和写分别试。PS_HOLD 必须重新打开；没有改成断电时，结果不能说改成了
  static const int lengths[] = {1, 2, 3, 4, 8, 1000};
  for (unsigned n = 0; n < sizeof lengths / sizeof *lengths; n++)
    for (int at = 0; at < steps + 8; at++)
      for (int kind = 1; kind < 4; kind++) {
        const enum pon_result result = cut(at, lengths[n], kind & 1, kind & 2);
        const bool on = chip.registers[PON_ENABLE] & PON_ENABLED, cuts = chip.registers[PON_CONTROL] == 4;
        CHECK((result == PON_CUTS) <= (on && cuts) && (result != PON_RESTARTS || (on && !cuts)) && (result != PON_DISABLED || !on) && (result != PON_UNTOUCHED || !chip.written));
        if (lengths[n] <= 8) CHECK(on);
        if (lengths[n] <= 2) CHECK(result == PON_CUTS);
        CHECK(chip.registers[PON_SPARE] == 2);                                        // 标记由调用者在成功以后才清
      }
  // 类型一直写不进去、重新打开一直不成功
  CHECK(cut(4, 6, false, true) == PON_RESTARTS && chip.registers[PON_CONTROL] == 7 && chip.registers[PON_ENABLE] == 0x80);
  memset(&chip, 0, sizeof chip);
  chip.registers[PON_CONTROL] = 7; chip.registers[PON_ENABLE] = 0x80; chip.registers[PON_SPARE] = 2; chip.lost_enable = true;
  CHECK(pon_cut_power(&port) == PON_DISABLED);
  // 标记：别的值不动，写不进去时如实报告
  static const struct { uint8_t value; bool fails; enum pon_mark result; uint8_t after; } marks[] = {
      {0, false, PON_MARK_OTHER, 0}, {1, false, PON_MARK_OTHER, 1}, {2, false, PON_MARK_CLEARED, 0}, {4, false, PON_MARK_OTHER, 4}, {0x2a, false, PON_MARK_OTHER, 0x2a}, {2, true, PON_MARK_KEPT, 2}};
  for (unsigned i = 0; i < sizeof marks / sizeof *marks; i++) {
    memset(&chip, 0, sizeof chip);
    chip.registers[PON_SPARE] = marks[i].value;
    chip.fail_writes = marks[i].fails; chip.fails = 1000;
    CHECK(pon_forget_recovery(&port, &before) == marks[i].result && before == marks[i].value && chip.registers[PON_SPARE] == marks[i].after);
    CHECK(marks[i].result != PON_MARK_OTHER || !chip.written);
  }
  printf("%s：%d 项检查，%d 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
