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

void battery_track(struct battery_tracker *t, struct battery_state *state, bool connected) {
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
