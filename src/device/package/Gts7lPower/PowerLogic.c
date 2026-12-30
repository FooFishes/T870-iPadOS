#include "PowerLogic.h"

bool battery_decode(uint16_t soc, uint16_t temperature, uint16_t voltage, uint16_t current, uint16_t cycles, struct battery_state *state) {
  int percent = (soc + 128) >> 8;                       // 每格 1/256 %
  state->percent = percent < 1 ? 1 : percent > 100 ? 100 : percent;
  state->millivolts = voltage * 5 / 64;                 // 每格 78.125 µV
  state->milliamps = (int16_t)current * 25 / 32;
  state->tenths = (int16_t)temperature * 10 / 256;      // 每格 1/256 度
  state->cycles = cycles / 100;                         // 每格 1 %
  return soc <= 110 << 8 && state->millivolts >= 2800 && state->millivolts <= 4600 && state->tenths > -300 && state->tenths < 900;
}

bool buttons_changed(struct button_filter *filter, uint8_t sample, uint8_t *stable) {
  bool settled = sample == filter->last && sample != filter->stable;
  filter->last = sample;
  if (settled) filter->stable = sample;
  *stable = filter->stable;
  return settled;
}

uint64_t clock_seconds(uint32_t counter, uint32_t offset) {
  uint64_t seconds = (uint64_t)counter + offset;
  return seconds >= 1767225600ull && seconds < 4102444800ull ? seconds : 0;
}

int temperature_decode(uint32_t status) {
  if (!(status >> 21 & 1)) return INT32_MIN;
  return (int)(status & 0xFFF) - (int)(status & 0x800) * 2;      // 12 位有符号数
}

int throttle_rows(int rows, int hottest, int limit) {
  if (hottest > 850) rows += hottest > 950 ? 3 : 1;
  else if (hottest < 750) rows--;
  return rows < 0 ? 0 : rows > limit ? limit : rows;
}
