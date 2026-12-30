#include "PowerLogic.h"

// ---- 电池 ----

bool battery_decode(uint16_t soc, uint16_t voltage, uint16_t current, uint16_t cycles, struct battery_state *state) {
  int percent = (soc + 128) >> 8;                       // 每格 1/256 %
  state->percent = percent < 1 ? 1 : percent > 100 ? 100 : percent;
  state->raw = soc;
  state->millivolts = voltage * 5 / 64;                 // 每格 78.125 µV
  state->milliamps = (int16_t)current * 25 / 32;
  state->cycles = cycles / 100;                         // 每格 1 %
  return soc <= 110 << 8 && state->millivolts >= 2800 && state->millivolts <= 4600;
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
  *state = (struct battery_state){.percent = percent, .raw = percent << 8, .millivolts = 3300 + 40 * percent, .milliamps = *connected ? 900 : -900, .tenths = 250, .charger = 250};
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

uint32_t adc_microvolts(uint32_t code) { return (uint32_t)((uint64_t)code * 1875000 / 0x70E4); }   // 满量程 0x70E4 相当于 1.875 伏

int thermistor_decode(enum thermistor which, uint32_t microvolts) {
  enum { HOTTEST = 900, STEP = 50, POINTS = 23 };          // 从 90 度起每 5 度一个点，越冷电压越高
  static const uint32_t tables[][POINTS] = {
    {0x2049F, 0x25C0F, 0x2C86D, 0x3460B, 0x3DB5F, 0x48F9F, 0x5173C, 0x5FCD8, 0x70543, 0x81293, 0x96D45, 0xAD040, 0xCBF7C, 0xE5BB5, 0x100B87, 0x11C1DB,
     0x1366CF, 0x14EFB0, 0x165AE2, 0x17900B, 0x18A122, 0x199305, 0x1A51D4},
    {0x1E62B, 0x23DBA, 0x2A7C3, 0x323A2, 0x3B642, 0x46898, 0x53C59, 0x61799, 0x724E2, 0x853F6, 0x99392, 0xAFBA4, 0xC7B65, 0xE1604, 0xFC4C4, 0x117799,
     0x131E94, 0x14AC37, 0x162066, 0x175D30, 0x1875A8, 0x196943, 0x1A33D6}};
  const uint32_t *table = tables[which];
  if (microvolts < table[0] || microvolts > table[POINTS - 1]) return INT32_MIN;
  unsigned i = 0;
  while (i + 2 < POINTS && microvolts > table[i + 1]) i++;
  return HOTTEST - STEP * (int)i - (int)((microvolts - table[i]) * STEP / (table[i + 1] - table[i]));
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
