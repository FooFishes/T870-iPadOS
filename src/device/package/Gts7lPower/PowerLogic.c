#include "PowerLogic.h"

// ---- 电池 ----

bool battery_decode(uint16_t soc, uint16_t temperature, uint16_t voltage, uint16_t current, uint16_t cycles, struct battery_state *state) {
  int percent = (soc + 128) >> 8;                       // 每格 1/256 %
  state->percent = percent < 1 ? 1 : percent > 100 ? 100 : percent;
  state->raw = soc;
  state->millivolts = voltage * 5 / 64;                 // 每格 78.125 µV
  state->milliamps = (int16_t)current * 25 / 32;
  state->tenths = (int16_t)temperature * 10 / 256;      // 每格 1/256 度
  state->cycles = cycles / 100;                         // 每格 1 %
  return soc <= 110 << 8 && state->millivolts >= 2800 && state->millivolts <= 4600 && state->tenths > -300 && state->tenths < 900;
}

void battery_track(struct battery_tracker *t, struct battery_state *state, bool connected, uint32_t second) {
  if (second - t->last > BATTERY_STALE) t->against = t->empty = 0;
  t->last = second;
  // 刚插上时充电器还在协商，电流可能仍是负的，先当作在充电
  if (connected != t->connected) { t->connected = t->charging = connected; t->against = 0; }
  const bool opposite = connected && (t->charging ? state->milliamps < -BATTERY_NOISE : state->milliamps > BATTERY_NOISE);
  t->against = opposite ? t->against + 1 : 0;
  if (t->against >= BATTERY_READINGS) { t->charging = !t->charging; t->against = 0; }

  const bool low = state->millivolts < BATTERY_EMPTY || (state->raw < 128 && state->millivolts < BATTERY_NOT_EMPTY);
  if (!low || state->milliamps >= 0) t->empty = 0;
  else if (t->empty < BATTERY_READINGS) t->empty++;
  if (t->empty == BATTERY_READINGS) state->percent = 0;
}

bool battery_must_stop(struct battery_guard *g, int percent, uint32_t second, bool stopping) {
  const bool empty = !percent;
  if (empty && !g->empty) g->due = second + BATTERY_PATIENCE;
  g->empty = empty;
  if (!empty || stopping || (int32_t)(second - g->due) < 0) return false;
  g->due = second + BATTERY_AGAIN;
  return true;
}

enum battery_supply battery_supply(const struct battery_state *s, bool powered, int read) {
  if (read < 0) return SUPPLY_UNKNOWN;
  // 旧的读数不能证明还有电，但那时已经快没电，现在只会更少。那时接着的电源也可能已经拔掉
  if (read > SUPPLY_OLD) return s->percent > SUPPLY_LOW ? SUPPLY_UNKNOWN : SUPPLY_ENDING;
  // 接着电源、电池也没有在放电，就不会突然断电
  return s->percent > SUPPLY_LOW || (powered && s->milliamps >= 0) ? SUPPLY_FINE : SUPPLY_ENDING;
}

void battery_script(unsigned step, struct battery_state *state, bool *connected) {
  enum { START = 21, PLUG = 9, UNPLUG = 12 };     // 第 9 步接上，第 12 步拔掉
  *connected = step >= PLUG && step < UNPLUG;
  const unsigned used = step < PLUG ? step : step < UNPLUG ? 2 * PLUG - step : step - 2 * (UNPLUG - PLUG - 1);
  const int percent = used < START ? (int)(START - used) : 0;
  *state = (struct battery_state){.percent = percent, .raw = percent << 8, .millivolts = 3300 + 40 * percent, .milliamps = *connected ? 900 : -900, .tenths = 250};
}

// ---- 充电 ----

void charger_decode(const uint8_t chip[CHARGER_COUNT], const uint8_t port[PORT_COUNT], struct charger_state *state) {
  const uint8_t mode = chip[0xB7 - CHARGER_FIRST] & 0x0F, input = chip[0xC0 - CHARGER_FIRST] & 0x7F, cutoff = chip[0xBB - CHARGER_FIRST] & 0x3F;
  state->connected = chip[0xB2 - CHARGER_FIRST] & CHARGER_CONNECTED;
  state->enabled = (0xA0E0 >> mode) & 1;          // 5、6、7、13、15 打开充电
  state->watchdog = chip[0xB7 - CHARGER_FIRST] & 0x10;
  state->phase = chip[0xB4 - CHARGER_FIRST] & 0x0F;
  state->expired = state->phase == 0x0B;
  state->input = input <= 3 ? 100 : (input + 1) * 25;
  state->charge = (chip[0xB9 - CHARGER_FIRST] & 0x3F) * 50;
  state->cutoff = cutoff == 0x39 ? 3900 : cutoff == 0x38 ? 3800 : cutoff >= 0x23 ? 4500 : cutoff <= 4 ? 4000 + 50 * cutoff : 4160 + 10 * cutoff;

  // 接口的 0x08：低两位是数据线的类型（1 电脑，2 可以多给电的电脑，3 充电器）；0x0A：低三位 1 表示由对方供电，4、5 位是它声明的电流
  const uint8_t line = port[0x08 - PORT_FIRST], pins = port[0x0A - PORT_FIRST], kind = line >> 3 & 7;
  static const int special[8] = {0, 2000, 500, 1000, 2000, 2400, 3000, 0};   // 各家充电器自己的约定
  const int declared = (pins & 7) == 1 ? (pins >> 4 & 3) == 3 ? 3000 : (pins >> 4 & 3) == 2 ? 1500 : 500 : 500;
  const int detected = (line & 3) == 3 ? special[kind] ? special[kind] : 1500 : (line & 3) == 2 ? 1500 : 500;
  state->offered = !state->connected ? 0 : declared > detected ? declared : detected;
}

// 温度在哪一段：limits 依次是第 0、1、2 段的上限（不含）和第 4、5 段的起点
static int band_of(int tenths, const int limits[5]) {
  for (int i = 0; i < 3; i++) if (tenths < limits[i]) return i;
  return tenths >= limits[4] ? 5 : tenths >= limits[3] ? 4 : 3;
}

void charge_update(struct charge_plan *plan, const struct charger_state *charger, const struct battery_state *battery) {
  static const int enter[5] = {1, 51, 151, 420, 500}, leave[5] = {20, 70, 170, 401, 481}, current[6] = {0, 750, 1850, 3150, 2750, 0};
  // 离正常越远越马上算数，往回走要多走 2 度，在边上不会来回切换
  const int now = band_of(battery->tenths, enter), calm = band_of(battery->tenths, leave), old = plan->band, cycles = battery->cycles;
  if (now <= CHARGE_NORMAL && old < CHARGE_NORMAL) plan->band = now < old ? now : calm > old ? calm : old;
  else if (now >= CHARGE_NORMAL && old > CHARGE_NORMAL) plan->band = now > old ? now : calm < old ? calm : old;
  else plan->band = now;

  const int full = cycles >= 1000 ? 4270 : cycles >= 700 ? 4320 : cycles >= 400 ? 4340 : cycles >= 300 ? 4360 : 4380;
  plan->full = charger->connected && battery->percent >= CHARGE_AGAIN && (plan->full || charger->phase == 4);
  plan->on = charger->connected && current[plan->band] && !plan->full;
  plan->input = charger->connected ? charger->offered : 500;
  plan->charge = plan->on ? current[plan->band] : 0;
  plan->cutoff = plan->band == CHARGE_NORMAL ? full : 4150;
}

unsigned charge_writes(const struct charge_plan *plan, const uint8_t chip[CHARGER_COUNT], struct charge_write writes[CHARGE_WRITES]) {
  const uint8_t mode = chip[0xB7 - CHARGER_FIRST] & 0x0F;
  if (mode != 0 && mode != 4 && mode != 5) return 0;                       // 其余的都在往外供电，或者没有见过
  const struct charge_write unlock = {0xBD, 0x0C, 0x0C}, stop = {0xB7, 0x1F, 0x14}, start = {0xB7, 0x1F, 0x15};   // 后两个都打开看门狗和降压供电
  const struct charge_write input = {0xC0, 0x7F, (uint8_t)(plan->input / 25 - 1)}, charge = {0xB9, 0x3F, (uint8_t)(plan->charge / 50)};
  const struct charge_write cutoff = {0xBB, 0x3F, (uint8_t)(plan->cutoff > 4200 ? (plan->cutoff - 4160) / 10 : (plan->cutoff - 4000) / 50)};
  // 解锁以后别的才写得进去。停止充电要先做，开始充电要等限制都写好
  const struct charge_write begin[] = {unlock, input, charge, cutoff, start}, end[] = {unlock, stop, input, cutoff};
  const struct charge_write *wanted = plan->on ? begin : end;
  unsigned count = 0;
  for (unsigned i = 0; i < (plan->on ? 5u : 4u); i++)
    if ((chip[wanted[i].at - CHARGER_FIRST] & wanted[i].mask) != wanted[i].value) writes[count++] = wanted[i];
  writes[count++] = (struct charge_write){0xBD, 0x03, 0x01};
  return count;
}

// ---- 按键 ----

bool buttons_changed(struct button_filter *filter, uint8_t sample, uint8_t *stable) {
  bool settled = sample == filter->last && sample != filter->stable;
  filter->last = sample;
  filter->misses = 0;
  if (settled) filter->stable = sample;
  *stable = filter->stable;
  return settled;
}

bool buttons_missed(struct button_filter *filter, uint8_t *stable) {
  if (filter->misses < BUTTON_MISSES) filter->misses++;
  const bool gone = filter->misses == BUTTON_MISSES && filter->stable;
  if (gone) filter->last = filter->stable = 0;
  *stable = filter->stable;
  return gone;
}

// ---- 时钟 ----

bool clock_counter(clock_reader read, void *context, uint32_t *counter) {
  for (int i = 0; i < 5; i++) {
    uint32_t first, second;
    if (read(context, &first) && read(context, &second) && first == second) { *counter = first; return true; }
  }
  return false;
}

uint64_t clock_seconds(uint32_t counter, uint32_t offset) {
  uint64_t seconds = (uint64_t)counter + offset;
  return seconds >= 1767225600ull && seconds < 4102444800ull ? seconds : 0;
}

// ---- 温度 ----

int temperature_decode(uint32_t status) {
  if (!(status >> 21 & 1)) return INT32_MIN;
  return (int)(status & 0xFFF) - (int)(status & 0x800) * 2;      // 12 位有符号数
}

int throttle_rows(int rows, int hottest, int limit) {
  if (hottest > 850) rows += hottest > 950 ? 3 : 1;
  else if (hottest < 750) rows--;
  return rows < 0 ? 0 : rows > limit ? limit : rows;
}

static int hotter(int a, int b) { return a > b ? a : b; }

int throttle_step(struct throttle *t, int cpu, int gpu, int other, int limit) {
  const int hottest = hotter(cpu, hotter(gpu, other));
  const bool blind = cpu == INT32_MIN;
  int rows = hottest == INT32_MIN ? t->rows : throttle_rows(t->rows, hottest, limit);
  t->blind = !blind ? 0 : t->blind < THROTTLE_BLIND ? t->blind + 1 : t->blind;
  if (blind && rows < t->rows) rows = t->rows;
  if (t->blind == THROTTLE_BLIND && rows < limit / 2) rows = limit / 2;
  return t->rows = rows;
}

int throttle_gpu(struct throttle *t, int gpu, int limit) {
  return t->gpu = throttle_rows(t->gpu, gpu == INT32_MIN ? 800 : gpu, limit);   // 读不到时保持不变
}

uint64_t next_tick(uint64_t due, uint64_t now, uint64_t period) {
  due += period;
  return due > now ? due : due + ((now - due) / period + 1) * period;
}

// ---- 状态记录 ----

void health_push(struct health_ring *ring, const struct health_sample *sample) {
  if (ring->next - ring->first == HEALTH_SAMPLES) { ring->first++; ring->lost++; }
  ring->samples[ring->next++ % HEALTH_SAMPLES] = *sample;
}

unsigned health_peek(const struct health_ring *ring, struct health_sample *out, unsigned most, uint64_t *from) {
  unsigned count = 0;
  *from = ring->first;
  for (; count < most && ring->first + count < ring->next; count++) out[count] = ring->samples[(ring->first + count) % HEALTH_SAMPLES];
  return count;
}

void health_written(struct health_ring *ring, uint64_t from, unsigned count) {
  const uint64_t end = from + count;
  // 写文件的时候又放进来的可能把这几条挤掉了，它们其实已经写好
  if (ring->first > from) ring->lost -= (ring->first < end ? ring->first : end) - from;
  if (ring->first < end) ring->first = end;
}

// ---- 收回 ----

// 先声明在用，再看有没有收回；收回的一方先写 closed，再看有没有在用。按这个顺序，两边不会同时以为可以用
bool lease_enter(struct lease *lease) {
  __atomic_store_n(&lease->busy, true, __ATOMIC_SEQ_CST);
  if (!__atomic_load_n(&lease->closed, __ATOMIC_SEQ_CST)) return true;
  lease_leave(lease);
  return false;
}
void lease_leave(struct lease *lease) { __atomic_store_n(&lease->busy, false, __ATOMIC_SEQ_CST); }
void lease_close(struct lease *lease) { __atomic_store_n(&lease->closed, true, __ATOMIC_SEQ_CST); }
bool lease_idle(const struct lease *lease) { return !__atomic_load_n(&lease->busy, __ATOMIC_SEQ_CST); }

// ---- 关机 ----

static bool pon_get(const struct pon *p, uint8_t at, uint32_t *value) {
  for (int i = 0; i < 3; i++) if (p->read(at, value)) return true;
  return false;
}

// 写入后读回，以读回的为准，不对就再写
static bool pon_set(const struct pon *p, uint8_t at, uint32_t value, unsigned attempts) {
  uint32_t now = 0;
  for (unsigned i = 0; i < attempts; i++) {
    if (i) p->wait(1000);
    p->write(at, value);
    if (pon_get(p, at, &now) && now == value) return true;
  }
  return false;
}

// 改类型之前要先关闭，并等待 10 个以上的睡眠时钟周期。关闭之后无论类型是否写成，都要重新打开，否则关机和重启都不起作用，所以多试几次
enum pon_result pon_cut_power(const struct pon *p) {
  uint32_t type, on;
  if (!pon_get(p, PON_CONTROL, &type) || !pon_get(p, PON_ENABLE, &on)) return PON_UNTOUCHED;
  if (pon_set(p, PON_ENABLE, on & ~(uint32_t)PON_ENABLED, 3)) {
    p->wait(500);
    pon_set(p, PON_CONTROL, (type & ~(uint32_t)PON_KINDS) | PON_CUT_POWER, 3);
  }
  pon_set(p, PON_ENABLE, on | PON_ENABLED, 20);
  if (!pon_get(p, PON_ENABLE, &on) || !pon_get(p, PON_CONTROL, &type)) return PON_UNKNOWN;
  return !(on & PON_ENABLED) ? PON_DISABLED : (type & PON_KINDS) == PON_CUT_POWER ? PON_CUTS : PON_RESTARTS;
}

enum pon_mark pon_forget_recovery(const struct pon *p, uint32_t *before) {
  if (!pon_get(p, PON_SPARE, before)) return PON_MARK_UNKNOWN;
  if (*before >> 1 != PON_RECOVERY) return PON_MARK_OTHER;   // 标记在 7:1 位，其他取值里有擦除数据等操作
  return pon_set(p, PON_SPARE, *before & 1, 3) ? PON_MARK_CLEARED : PON_MARK_KEPT;
}
