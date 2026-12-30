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

static uint64_t min(uint64_t a, uint64_t b) { return a < b ? a : b; }
static uint64_t max(uint64_t a, uint64_t b) { return a > b ? a : b; }

// 系统每读一块写一次位置。它在读之前写还是读之后写并不确定，所以最后一块不算读完。
// 一块有多大，从两次看到的位置得知，隔得久时中间可能有好几块，不算。这个数在共享内存里，跑到时钟前面或者往回走的都不可信
static void follow(struct audio_feed *feed, uint64_t now, uint64_t client)
{
  if (client != feed->client) {
    bool forward = feed->plausible && client > feed->client && client <= now;
    if (!forward) feed->block = 0;
    else if (now - feed->looked <= AUDIO_RATE / 50) feed->block = client - feed->client;
    feed->read = !forward ? 0 : feed->block ? max(feed->client, client - min(client, feed->block)) : feed->client;
    if (forward) feed->moved = now;
    feed->plausible = client <= now && feed->ticked;    // 启动后第一次看到的可能是上一次录音留下的
    feed->client = client;
  }
  feed->looked = now;
}

// 看不出系统读到了哪里。正常时每读一块就动一次，两块以上的时间没有往前动，就当它不会再动了；
// 一直在动，却比按时钟应当读到的地方落后两块以上，也不能当作真的读到了那里（实测落后时钟 2048 到 3072 帧，刚启动时 5120）。
// 刚启动时系统还没有开始读，每次读 4096 帧时要过两圈才看得出来
static bool blind(const struct audio_feed *feed, uint64_t now)
{
  uint64_t patience = feed->moved ? 2 * max(feed->block, AUDIO_BLOCK) + AUDIO_READ_BEHIND : 2 * AUDIO_RING_FRAMES;
  return now > feed->moved + patience || (feed->moved && now > feed->client + patience + AUDIO_READ_BEHIND);
}

// 推进到“读完的位置再加一圈”。stalled 表示断流了，这时只有定时器在清零，要按它最近最晚的一次来准备
static void advance(struct audio_feed *feed, int16_t *ring, uint64_t now, uint64_t client, bool stalled)
{
  follow(feed, now, client);
  uint64_t reader = now > AUDIO_READ_BEHIND ? now - AUDIO_READ_BEHIND : 0;      // 系统最多读到这里
  uint64_t read = min(feed->read, reader), target = now + AUDIO_AHEAD;
  if (read) target = max(target, read + AUDIO_RING_FRAMES);
  // 定时器正在晚的这一次也算
  uint64_t late = max(max(feed->recent[0], feed->recent[1]), feed->ticked ? now - feed->ticked : 0) + AUDIO_RATE / 100, needed = 0;
  bool unknown = blind(feed, now);
  if (unknown) {
    target = max(target, reader + AUDIO_BLIND);
    needed = min(late, AUDIO_BLIND_MOST);
  }
  if (stalled) needed = min(max(late, AUDIO_SLOW + AUDIO_RATE / 100), AUDIO_RING_FRAMES);
  if (feed->running && reader > feed->cleared) {
    feed->exposed += reader - feed->cleared;
    if (unknown) needed = AUDIO_RING_FRAMES;            // 已经来不及了，也不知道它读到哪里：整圈都不要，之后的声音照常对准
  }
  uint64_t kept = target;
  if (reader + needed > target) target = reader + needed;
  if (target <= feed->cleared) return;
  // 比平时多清掉的，是系统还没有读的声音
  uint64_t from = max(kept, feed->cleared) - AUDIO_RING_FRAMES, to = min(target - AUDIO_RING_FRAMES, feed->next);
  if (target > kept && to > from) feed->hushed += to - from;
  // 隔了一圈以上才来时，整圈都是旧的
  uint32_t count = target - feed->cleared < AUDIO_RING_FRAMES ? (uint32_t)(target - feed->cleared) : AUDIO_RING_FRAMES;
  audio_ring_write(ring, target - count, 0, count);
  feed->cleared = target;
}

uint32_t audio_feed_idle(struct audio_feed *feed, int16_t *ring, uint64_t now, uint64_t client)
{
  uint64_t gap = feed->ticked ? now - feed->ticked : 0;
  uint64_t bucket = now / (5 * AUDIO_RATE);
  if (bucket != feed->bucket) {
    feed->recent[1] = bucket == feed->bucket + 1 ? feed->recent[0] : 0;
    feed->recent[0] = 0;
    feed->bucket = bucket;
  }
  feed->recent[0] = max(feed->recent[0], gap);
  feed->slowest = max(feed->slowest, gap);
  advance(feed, ring, now, client, now - feed->arrived > AUDIO_STALLED);
  feed->ticked = max(now, 1);
  return blind(feed, now) ? 5 : 10;
}

void audio_feed_write(struct audio_feed *feed, int16_t *ring, uint64_t now, uint64_t client, const int16_t *source, uint32_t count)
{
  advance(feed, ring, now, client, false);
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

bool audio_flows(struct audio_flow *flow, uint32_t delivered)
{
  uint32_t arrived = delivered - flow->before, balance = flow->missing + AUDIO_RATE * 3 / 4;
  flow->before = delivered;
  flow->missing = balance > arrived ? balance - arrived : 0;
  return arrived && flow->missing < AUDIO_RATE;
}

static struct audio_point point(const struct audio_feed *feed, uint64_t now)
{
  return (struct audio_point){now, feed->placed + feed->late + feed->surplus, feed->placed};
}
static struct audio_share share(const struct audio_point *from, const struct audio_point *to)
{
  uint64_t time = to->now - from->now, placed = to->placed - from->placed;
  if (!time) return (struct audio_share){0, 0};
  return (struct audio_share){(uint32_t)((to->received - from->received) * AUDIO_RATE / time), placed < time ? (uint32_t)((time - placed) * 1000 / time) : 0};
}

struct audio_share audio_quality_recent(const struct audio_quality *quality)
{
  const uint32_t slots = AUDIO_QUALITY_SECONDS + 1, last = quality->count - 1;
  if (quality->count < 2) return (struct audio_share){0, 0};
  return share(&quality->points[(last < slots ? 0 : last + 1) % slots], &quality->points[last % slots]);
}

struct audio_share audio_quality_total(const struct audio_quality *quality, const struct audio_feed *feed, uint64_t now)
{
  const struct audio_point end = point(feed, now);
  return quality->count ? share(&quality->first, &end) : (struct audio_share){0, 1000};
}

bool audio_quality_check(struct audio_quality *quality, const struct audio_feed *feed, uint64_t now)
{
  const uint32_t slots = AUDIO_QUALITY_SECONDS + 1;
  if (!feed->running || (quality->count && now - quality->points[(quality->count - 1) % slots].now < AUDIO_RATE)) return false;
  const struct audio_point here = point(feed, now);
  if (!quality->count) quality->first = here;
  quality->points[quality->count++ % slots] = here;
  if (quality->count < 4) return false;                 // 时间太短，早晚一段就差百分之几
  uint32_t silence = audio_quality_recent(quality).silence;
  if (silence > quality->worst) quality->worst = silence;
  bool poor = quality->poor ? silence > 5 : silence > 20, changed = poor != quality->poor;
  quality->poor = poor;
  quality->changes += changed;
  return changed;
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
