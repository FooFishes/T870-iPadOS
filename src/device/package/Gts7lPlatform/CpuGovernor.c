#include "CpuGovernor.h"

// 单位是毫秒。budget 是一帧里允许高优先级线程用的时间：120 Hz 的一帧有 8.3 毫秒，后面还要合成和送显
enum { windowLength = 4, budget = 2, holdTime = 40, fallStep = 4, touchTime = 100 };

unsigned governor_row(const uint16_t *table, unsigned rows, unsigned mhz) {
  unsigned row = 0;
  while (row + 1 < rows && table[row] < mhz) row++;
  return row;
}

void governor_init(struct governor_domain *d, const uint16_t *mhz, unsigned rows, unsigned cores, unsigned interactive, uint64_t millisecond, uint64_t now) {
  *d = (struct governor_domain){.rows = rows < GOVERNOR_ROWS ? rows : GOVERNOR_ROWS, .cores = cores < GOVERNOR_CORES ? cores : GOVERNOR_CORES};
  for (unsigned i = 0; i < d->rows; i++) d->mhz[i] = mhz[i];
  d->row = d->background = d->rows - 1;
  d->interactive = governor_row(d->mhz, d->rows, interactive);
  d->millisecond = millisecond;
  d->window = now;
  d->hold = now + holdTime * millisecond;
  for (unsigned i = 0; i < d->cores; i++) d->core[i].since = now;
}

// 到 now 为止的工作量按当前档位计算，所以换档之前要先记账
static void account(struct governor_domain *d, struct governor_core *core, uint64_t now) {
  if (now <= core->since) return;   // 各核心的时间戳取得有先后
  if (core->running != GOVERNOR_IDLE) {
    const uint64_t time = now - core->since, work = time * d->mhz[d->row];
    core->busy += time;
    core->work += work;
    if (core->running == GOVERNOR_HIGH) core->high[0] += work;
  }
  core->since = now;
}

static void close_window(struct governor_domain *d, uint64_t now) {
  const uint64_t length = now - d->window;
  // 很久没有切换过线程的窗口说明不了最近一帧
  const bool recent = length < 3 * windowLength * d->millisecond;
  for (unsigned i = 0; i < d->cores; i++) {
    struct governor_core *core = &d->core[i];
    core->rate = (uint32_t)(core->work / length);
    core->full = core->busy >= length - length / 8;
    core->high[1] = recent ? core->high[0] : 0;
    core->high[0] = core->busy = core->work = 0;
  }
  d->window = now;
}

static unsigned most(unsigned a, unsigned b) { return a > b ? a : b; }

static unsigned wanted_mhz(const struct governor_domain *d, const struct governor_core *core) {
  const unsigned load = core->full ? most(d->mhz[d->row] * 3 / 2, core->rate * 5 / 4) : core->rate * 5 / 4;
  return most(load, (unsigned)((core->high[0] + core->high[1]) / (budget * d->millisecond)));
}

uint64_t governor_check(struct governor_domain *d, uint64_t now) {
  const uint64_t ms = d->millisecond;
  const unsigned lowest = d->rows > 1 ? 1 : 0, top = d->rows - 1 > d->reduced + lowest ? d->rows - 1 - d->reduced : lowest;
  enum governor_load busiest = GOVERNOR_IDLE;
  uint64_t high = 0;
  for (unsigned i = 0; i < d->cores; i++) account(d, &d->core[i], now);
  if (now >= d->window + windowLength * ms) close_window(d, now);

  unsigned mhz = 0;
  for (unsigned i = 0; i < d->cores; i++) {
    const struct governor_core *core = &d->core[i];
    mhz = most(mhz, wanted_mhz(d, core));
    if (core->running > busiest) busiest = core->running;
    if (core->running == GOVERNOR_HIGH && core->high[0] + core->high[1] > high) high = core->high[0] + core->high[1];
  }
  unsigned target = governor_row(d->mhz, d->rows, mhz);
  if (busiest == GOVERNOR_HIGH || now < d->touched) target = most(target, d->interactive);
  if (busiest == GOVERNOR_LOW && target > d->background) target = d->background;
  if (target > top) target = top;

  if (target >= d->row) {
    d->row = target;
    if (target) d->hold = now + holdTime * ms;
  } else if (now >= d->hold) {
    const unsigned step = d->row / 8 + 1, slower = d->row > step ? d->row - step : 0;
    d->row = busiest == GOVERNOR_IDLE ? target : most(target, slower);
    d->hold = now + fallStep * ms;
  }
  if (d->row > top) d->row = top;

  uint64_t next = 0;
  if (busiest == GOVERNOR_HIGH && d->row < top) {
    // 高优先级线程照现在的速度做下去，什么时候会超出预算
    const uint64_t used = high / d->mhz[d->row], left = budget * ms > used ? budget * ms - used : 0;
    next = now + (left > ms / 2 ? left : ms / 2);
  } else if (busiest == GOVERNOR_NORMAL && d->row < top) {
    next = d->window + windowLength * ms;
  } else if (busiest == GOVERNOR_IDLE && d->row > 0) {
    next = d->hold > d->window + windowLength * ms ? d->hold : d->window + windowLength * ms;
    if (next < d->touched) next = d->touched;
  }
  return next && next <= now ? now + ms / 2 : next;
}

uint64_t governor_switch(struct governor_domain *d, unsigned index, enum governor_load load, uint64_t now) {
  struct governor_core *core = &d->core[index];
  account(d, core, now);
  core->running = load;
  return governor_check(d, now);
}

uint64_t governor_touch(struct governor_domain *d, uint64_t now) {
  d->touched = now + touchTime * d->millisecond;
  return governor_check(d, now);
}

// 本机设备树 qcom,cpu0-cpu-l3-lat 和 qcom,cpu4-cpu-l3-lat 的对应表，超出表的用缓存的最高档。
// 设备树在 2419 MHz 时只要 1516，这里从 2342 MHz 往上就用最高档：真机上缓存升到最高后卡顿明显变少
struct pair { uint16_t cpu, cache; };
static const struct pair smallCores[] = {{300, 300}, {403, 403}, {518, 518}, {691, 614}, {883, 825}, {1075, 921}, {1171, 1017}, {1344, 1132}, {1420, 1228}, {1516, 1324}, {1612, 1516}};
static const struct pair bigCores[] = {{300, 300}, {825, 614}, {1171, 825}, {1478, 1017}, {1670, 1228}, {2054, 1324}, {2342, 1516}};

unsigned governor_cache_mhz(bool big, unsigned mhz) {
  const struct pair *table = big ? bigCores : smallCores;
  const unsigned count = big ? sizeof(bigCores) / sizeof(*bigCores) : sizeof(smallCores) / sizeof(*smallCores);
  for (unsigned i = 0; i < count; i++)
    if (mhz <= table[i].cpu) return table[i].cache;
  return UINT16_MAX;
}

// 设备树 qcom,cpu4-llcc-ddr-lat：1286 MHz 以上需要的带宽超过引导程序留下的那一票
bool governor_wants_memory(unsigned mhz) { return mhz > 1286; }
