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

_Static_assert(AUDIO_AHEAD > AUDIO_FEED_SLACK, "放进来的声音不能越过已经清零的地方");

void audio_feed_start(struct audio_feed *feed, int16_t *ring)
{
  audio_ring_write(ring, 0, 0, AUDIO_RING_FRAMES);
  *feed = (struct audio_feed){.cleared = AUDIO_RING_FRAMES};
}

void audio_feed_idle(struct audio_feed *feed, int16_t *ring, uint64_t now)
{
  uint64_t target = now + AUDIO_AHEAD;
  if (target <= feed->cleared) return;
  // 隔了一圈以上才来时，整圈都是旧的
  uint32_t count = target - feed->cleared < AUDIO_RING_FRAMES ? (uint32_t)(target - feed->cleared) : AUDIO_RING_FRAMES;
  audio_ring_write(ring, target - count, 0, count);
  feed->cleared = target;
}

void audio_feed_write(struct audio_feed *feed, int16_t *ring, uint64_t now, const int16_t *source, uint32_t count)
{
  audio_feed_idle(feed, ring, now);
  if (!count) return;
  uint64_t waited = now - feed->arrived;
  feed->arrived = now;
  if (!feed->running) {                                 // 第一段的末尾就是现在
    feed->running = true;
    feed->next = now > count ? now - count : 0;
  } else if (feed->next + count > now + AUDIO_FEED_SLACK) {
    feed->surplus += count;                             // 不能往回写，前面的可能已经读走
    return;
  } else {
    bool behind = feed->next + count + AUDIO_FEED_SLACK < now;
    if (behind && feed->behind && waited >= count / 2) {
      feed->jumps++;
      feed->silent += now - count - feed->next;
      feed->next = now - count;
      behind = false;
    }
    feed->behind = behind;
  }
  // 更早的位置已经属于下一圈
  uint64_t start = feed->next, oldest = feed->cleared > AUDIO_RING_FRAMES ? feed->cleared - AUDIO_RING_FRAMES : 0;
  uint32_t lost = start >= oldest ? 0 : oldest - start < count ? (uint32_t)(oldest - start) : count;
  audio_ring_write(ring, start + lost, source ? source + lost * AUDIO_CHANNELS : 0, count - lost);
  feed->next += count;
  feed->late += lost;
  feed->placed += count - lost;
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
