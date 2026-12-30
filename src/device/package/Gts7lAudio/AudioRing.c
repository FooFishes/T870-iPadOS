#include "AudioRing.h"

// 先算整秒再算余数，长时间运行也不会溢出
static uint64_t scale(uint64_t value, uint64_t from, uint64_t to)
{
  return value / from * to + value % from * to / from;
}

uint64_t audio_wrap_time(const struct audio_clock *clock, uint64_t wrap)
{
  return clock->start + scale(wrap * AUDIO_RING_FRAMES, AUDIO_RATE, clock->ticks);
}

uint64_t audio_frames(const struct audio_clock *clock, uint64_t now)
{
  return now > clock->start ? scale(now - clock->start, clock->ticks, AUDIO_RATE) : 0;
}

uint64_t audio_wraps(const struct audio_clock *clock, uint64_t now)
{
  uint64_t wrap = audio_frames(clock, now) / AUDIO_RING_FRAMES;
  // 两次取整可能差一个计时单位，以 audio_wrap_time 为准
  return audio_wrap_time(clock, wrap + 1) <= now ? wrap + 1 : wrap;
}

// 正弦用递推计算：y[n+1] = 2 cos(w) y[n] - y[n-1]，w = 2π * 75 / 8192。内核里不用浮点数
#define TWO_COS_W 2143931570LL      // 2 cos(w) * 2^30
#define SIN_W 61732166LL            // sin(w) * 2^30
_Static_assert(AUDIO_TONE_CYCLES == 75 && AUDIO_RING_FRAMES == 8192, "上面两个常数由这两个数算出");

void audio_fill_tone(int16_t *ring, int16_t amplitude)
{
  int64_t before = -SIN_W, now = 0;
  for (uint32_t i = 0; i < AUDIO_RING_FRAMES; i++) {
    ring[i] = (int16_t)(now * amplitude / (1 << 30));
    int64_t next = (TWO_COS_W * now + (1 << 29)) / (1 << 30) - before;
    before = now;
    now = next;
  }
}

void audio_ring_write(int16_t *ring, uint64_t frame, const int16_t *source, uint32_t count)
{
  uint32_t at = (uint32_t)(frame % AUDIO_RING_FRAMES);
  for (uint32_t i = 0; i < count; i++) {
    ring[at] = source ? source[i * AUDIO_CHANNELS] : 0;
    if (++at == AUDIO_RING_FRAMES) at = 0;
  }
}

uint64_t audio_feed_place(struct audio_feed *feed, uint64_t now, uint32_t count)
{
  uint64_t end = feed->next + count;
  if (!feed->running || end + AUDIO_FEED_SLACK < now || end > now + AUDIO_FEED_SLACK) {
    if (feed->running) feed->jumps++;
    feed->running = true;
    feed->next = now > count ? now - count : 0;
  }
  uint64_t start = feed->next;
  feed->next += count;
  return start;
}

uint32_t audio_peak(const int16_t *samples, uint32_t count)
{
  uint32_t peak = 0;
  for (uint32_t i = 0; i < count; i++) {
    uint32_t value = (uint32_t)(samples[i] < 0 ? -(int32_t)samples[i] : samples[i]);
    if (value > peak) peak = value;
  }
  return peak;
}

void audio_level_add(struct audio_level *level, const int16_t *samples, uint32_t frames)
{
  for (uint32_t i = 0; i < frames * AUDIO_CHANNELS; i++) {
    uint32_t channel = i % AUDIO_CHANNELS;
    int32_t value = samples[i];
    uint32_t size = (uint32_t)(value < 0 ? -value : value);
    if (size > level->peak[channel]) level->peak[channel] = size;
    level->sum[channel] += value;
    level->squares[channel] += (uint64_t)size * size;
  }
  level->frames += frames;
}

int32_t audio_level_mean(const struct audio_level *level, uint32_t channel)
{
  return level->frames ? (int32_t)(level->sum[channel] / (int64_t)level->frames) : 0;
}

uint32_t audio_level_rms10(const struct audio_level *level, uint32_t channel)
{
  if (!level->frames) return 0;
  // 100 * (平方的平均 - 平均的平方)。平均值用万分之一做单位，免得取整的误差盖过很小的声音
  int64_t mean = level->sum[channel] * 10000 / (int64_t)level->frames;
  uint64_t squares = level->squares[channel] / level->frames * 100 + level->squares[channel] % level->frames * 100 / level->frames;
  uint64_t offset = (uint64_t)(mean * mean) / 1000000, rest = squares > offset ? squares - offset : 0, root = 0;
  for (uint64_t bit = 1u << 19; bit; bit >>= 1) if ((root | bit) * (root | bit) <= rest) root |= bit;
  return (uint32_t)root;
}

bool audio_pick_update(struct audio_pick *pick, const int16_t *samples, uint32_t frames)
{
  audio_level_add(&pick->level, samples, frames);
  if (pick->level.frames < AUDIO_PICK_FRAMES) return false;
  uint32_t other = (pick->channel + 1) % AUDIO_CHANNELS;
  bool change = audio_level_rms10(&pick->level, pick->channel) < AUDIO_SILENT_RMS10 && audio_level_rms10(&pick->level, other) >= AUDIO_SILENT_RMS10;
  if (change) pick->channel = other;
  pick->level = (struct audio_level){0};
  return change;
}
