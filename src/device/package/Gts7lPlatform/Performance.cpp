// SPDX-License-Identifier: MIT
// 性能控制。苹果设备上由 CLPC 驱动做这件事，内核为它留了接口：每次切换线程、时间片用完、优先级变化时都调用它。
// 本机没有 CLPC，由这里接上：让处理器频率跟随负载，统计各类线程在大小核上的时间，允许小核的线程借用空闲的大核。
//
// 启动参数
//   gts7l-cpufreq=4 到 6（模拟 14 到 16）  频率跟随负载，见 CpuFrequency.cpp；决策在 CpuGovernor.c
//   gts7l-cpufreq-climb=N  从 4 或 5 开始，每 N 秒升一级，直到 6。一次启动就能试完三级
//   gts7l-placement=N  每 N 秒记录各类线程在大小核上占用的时间、等待的时间，以及频率
//   gts7l-sched=1      小核都忙时，后台线程可以用空闲的大核。小核空出来后内核自己把它们移回去
//   gts7l-sched-test=N 两种设置交替各测 N 次，每次约 7 秒，见 SchedulerTest.cpp
//
// 回调里中断是关着的，有时还持有线程的锁，所以只能使用自己的自旋锁和定时器，不能唤醒线程、不能写日志。
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
extern "C" {
#include <arm/machine_routines.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <kern/timer_call.h>
int cpu_number(void);
unsigned int cpu_broadcast_xcall_simple(boolean_t self, void (*function)(void *), void *argument);
void FlushPoU_Dcache(void);   // osfmk/arm64/caches_asm.s
void dcache_incoherent_io_flush64(addr64_t pa, unsigned int count, unsigned int remaining, unsigned int *result);   // osfmk/arm/caches.c
void dcache_incoherent_io_store64(addr64_t pa, unsigned int count, unsigned int remaining, unsigned int *result);
extern bool idle_cache_flush;  // idle-cache-flush.patch，启动参数 gts7l-idle-flush
int kernel_sysctlbyname(const char *name, void *old, size_t *size, void *value, size_t length);   // bsd/sys/sysctl.h
}
#include "CpuFrequency.h"
#include "CpuGovernor.h"

#define LOG(format, ...) IOLog("Gts7lPerformance: " format "\n", ##__VA_ARGS__)

void schedulerTest(const char *setting);        // SchedulerTest.cpp
extern "C" int gts7l_memory_vote(bool fast);    // Gts7lPcie。1 成功，0 这次没有成功，-1 不能用

namespace {
constexpr unsigned cores = 8, domains = 3, classes = PERFCONTROL_CLASS_MAX;
constexpr unsigned firstCore[domains] = {0, 4, 7}, coreCount[domains] = {4, 3, 1};
constexpr unsigned interactive[domains] = {1344, 1574, 1516};   // 界面线程一运行就给的频率，MHz
constexpr const char *classNames[classes] = {"", "idle", "kernel", "realtime", "background", "utility", "default", "ui", "above-ui", "initiated"};

unsigned domainOf(unsigned cpu) { return cpu < 4 ? 0 : cpu < 7 ? 1 : 2; }

// 在运行的核心，每个一位。启动参数 cpus=4 或者大核没有启动时，不能假设八个都在
uint32_t runningCores;
void markRunning(void *) {
  const int cpu = cpu_number();
  if (cpu >= 0 && cpu < static_cast<int>(cores)) __atomic_or_fetch(&runningCores, 1u << cpu, __ATOMIC_RELAXED);
}
bool isRunning(unsigned cpu) { return runningCores >> cpu & 1; }

enum governor_load loadOf(unsigned kind) {
  switch (kind) {
    case PERFCONTROL_CLASS_IDLE: return GOVERNOR_IDLE;
    case PERFCONTROL_CLASS_BACKGROUND: case PERFCONTROL_CLASS_UTILITY: return GOVERNOR_LOW;
    case PERFCONTROL_CLASS_KERNEL: case PERFCONTROL_CLASS_NONUI: return GOVERNOR_NORMAL;
    default: return GOVERNOR_HIGH;
  }
}

// ---- 频率 ----
struct Governed {
  struct governor_domain state;
  IOSimpleLock *lock;
  timer_call_data_t timer;
  uint64_t armed, since, time[GOVERNOR_ROWS];   // 定时器的时间；从什么时候起在这一档；每一档累计的时间
  uint32_t changes, checks;
};
Governed governed[domains];
bool governing;
unsigned reducedRows;

IOSimpleLock *cacheLock;
uint16_t cacheTable[GOVERNOR_ROWS];
unsigned cacheRows, cacheRow, cacheWanted[domains], cacheChanges;

timer_call_data_t memoryTimer;
thread_call_t memoryCall;
bool memoryFollows, memoryWanted[domains];
uint64_t millisecond;

bool wantsMemory() { return __atomic_load_n(&memoryWanted[1], __ATOMIC_SEQ_CST) || __atomic_load_n(&memoryWanted[2], __ATOMIC_SEQ_CST); }
int requestMemory(bool fast) { return cpufreqSimulated() ? 1 : gts7l_memory_vote(fast); }
struct governor_memory bandwidth = {.wanted = wantsMemory, .request = requestMemory, .clock = mach_absolute_time};
const char *memoryState() {
  static const char *const names[] = {"not confirmed", "slow", "fast"};
  return memoryFollows && !bandwidth.unusable ? names[bandwidth.confirmed] : "fixed";
}

// 投票要等硬件确认，只能在线程里做。同一时间只能有一个线程在做，否则记下的可能不是硬件最后收到的，之后就不会再请求。
// 所以 memoryCall 有 ONCE：运行期间定时器又到，会在返回后再运行一次
void voteMemory(thread_call_param_t, thread_call_param_t) {
  const unsigned before = bandwidth.failures;
  const uint64_t next = governor_memory_run(&bandwidth);
  const unsigned failures = bandwidth.failures;
  if (before && !failures) LOG("memory bandwidth: %s after %u failures", memoryState(), before);
  if (!before && failures) LOG("memory bandwidth: the request was not confirmed, trying again");
  if (before < failures && failures == GOVERNOR_MEMORY_TRIES) LOG("memory bandwidth: %u failures in a row, asking again every %u s", failures, GOVERNOR_MEMORY_PROBE / 1000);
  if (next) timer_call_enter(&memoryTimer, next, TIMER_CALL_SYS_BACKGROUND);
}
void memoryDue(timer_call_param_t, timer_call_param_t) { if (!governor_memory_settled(&bandwidth)) thread_call_enter(memoryCall); }

// 域的档位变了以后，缓存取三个域里最高的需要，内存看大核。需要变快时立刻申请，变慢时等 200 毫秒
void follow(unsigned index, unsigned mhz, uint64_t now) {
  if (__atomic_load_n(&cacheRows, __ATOMIC_ACQUIRE)) {
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(cacheLock);
    // 停在最低档的域没有什么负载，不替它要缓存
    cacheWanted[index] = mhz == governed[index].state.mhz[0] ? 0 : governor_cache_mhz(index != 0, mhz);
    const unsigned row = governor_row(cacheTable, cacheRows, max(cacheWanted[0], max(cacheWanted[1], cacheWanted[2])));
    if (row != cacheRow) { cacheRow = row; cacheChanges++; cpufreqRequest(cacheDomain, row); }
    IOSimpleLockUnlockEnableInterrupt(cacheLock, state);
  }
  if (__atomic_load_n(&memoryFollows, __ATOMIC_ACQUIRE) && index != 0 && governor_wants_memory(mhz) != memoryWanted[index]) {
    __atomic_store_n(&memoryWanted[index], !memoryWanted[index], __ATOMIC_SEQ_CST);
    const bool fast = wantsMemory();
    timer_call_enter(&memoryTimer, now + (fast ? 0 : 200 * millisecond), fast ? TIMER_CALL_SYS_CRITICAL : TIMER_CALL_SYS_BACKGROUND);
  }
}

template <typename Decide> void update(unsigned index, uint64_t now, Decide decide) {
  Governed &domain = governed[index];
  const IOInterruptState state = IOSimpleLockLockDisableInterrupt(domain.lock);
  const unsigned before = domain.state.row;
  const uint64_t next = decide(domain.state);
  const unsigned row = domain.state.row;
  domain.checks++;
  if (row != before) {
    cpufreqRequest(index, row);
    if (now > domain.since) { domain.time[before] += now - domain.since; domain.since = now; }
    domain.changes++;
    follow(index, domain.state.mhz[row], now);
  }
  // 定时器早到一点没有关系，只在相差较多时才重设
  if (next && (!domain.armed || next < domain.armed || next > domain.armed + 4 * millisecond)) {
    domain.armed = next;
    timer_call_enter(&domain.timer, next, TIMER_CALL_SYS_CRITICAL);
  }
  IOSimpleLockUnlockEnableInterrupt(domain.lock, state);
}

void due(timer_call_param_t parameter, timer_call_param_t) {
  const unsigned index = static_cast<unsigned>(reinterpret_cast<uintptr_t>(parameter));
  const uint64_t now = mach_absolute_time();
  update(index, now, [&](struct governor_domain &state) { governed[index].armed = 0; return governor_check(&state, now); });
}

// 三级缓存从第 5 级、内存从第 6 级开始跟随。在这之前它们一直是最高，所以运行中也能打开。只在启动线程里调用
void enableLevel(unsigned level) {
  if (level >= 5 && !cacheRows && cacheLock) {
    const unsigned rows = cpufreqTable(cacheDomain, cacheTable);
    cacheRow = rows ? rows - 1 : 0;
    if (rows) cpufreqRequest(cacheDomain, cacheRow);
    __atomic_store_n(&cacheRows, rows, __ATOMIC_RELEASE);
  }
  // 第一次请求没有成功也开始跟随，由 voteMemory 再试。以前会一直停在启动时的带宽
  if (level >= 6 && !memoryFollows && memoryCall) { voteMemory(nullptr, nullptr); __atomic_store_n(&memoryFollows, !bandwidth.unusable, __ATOMIC_RELEASE); }
  for (unsigned d = 0; d < domains; d++) {
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(governed[d].lock);
    follow(d, governed[d].state.mhz[governed[d].state.row], mach_absolute_time());
    IOSimpleLockUnlockEnableInterrupt(governed[d].lock, state);
  }
  LOG("level %u: cores follow the load%s, cache %s, memory %s", level, cpufreqSimulated() ? " (simulated)" : "", cacheRows ? "follows" : "fixed", memoryFollows ? "follows" : "fixed");
}

bool startGovernor() {
  if (cpufreqMode() < 4) return false;
  cpufreqExamine();
  const uint64_t now = mach_absolute_time();
  uint16_t table[GOVERNOR_ROWS];
  for (unsigned d = 0; d < domains; d++) {
    const unsigned rows = cpufreqTable(d, table);
    governed[d].lock = IOSimpleLockAlloc();
    if (rows < 2 || !governed[d].lock) { LOG("domain %u has no usable frequency table, the governor stays off", d); return false; }
    governor_init(&governed[d].state, table, rows, coreCount[d], interactive[d], millisecond, now);
    if (d != 0) governed[d].state.background = governed[d].state.interactive;   // 借用大核的后台任务不值得用最高频
    governed[d].since = now;
    cacheWanted[d] = UINT16_MAX;
    timer_call_setup(&governed[d].timer, due, reinterpret_cast<timer_call_param_t>(static_cast<uintptr_t>(d)));
    cpufreqRequest(d, rows - 1);
  }
  cacheLock = IOSimpleLockAlloc();
  memoryCall = thread_call_allocate_with_options(voteMemory, nullptr, THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
  bandwidth.millisecond = millisecond;
  timer_call_setup(&memoryTimer, memoryDue, nullptr);
  memoryWanted[1] = memoryWanted[2] = true;
  enableLevel(cpufreqMode());
  return true;
}

// 每一级结束时量一次有负载时读内存的速度，和第 4 级相同说明缓存和内存升得够快。
// 升级之前先写日志，整机停住时能看出停在哪一步
void climb() {
  uint32_t seconds = 0;
  if (!governing || !PE_parse_boot_argn("gts7l-cpufreq-climb", &seconds, sizeof(seconds)) || !seconds) return;
  for (unsigned level = cpufreqMode();; level++) {
    uint64_t cache, memory;
    IOSleep(seconds * 1000);
    cpufreqMemorySpeed(&cache, &memory);
    LOG("level %u under load on cpu %d: 1 MiB %llu ps, 32 MiB %llu ps per read, cache runs at %u MHz, memory %s", level, cpu_number(), cache, memory, cpufreqRunning(cacheDomain),
        memoryState());
    if (level >= 6) return;
    LOG("level %u starts now", level + 1);
    enableLevel(level + 1);
  }
}

// ---- 统计 ----
struct alignas(128) Usage {
  uint64_t since, time[classes], wait[classes], longest[classes];   // 只由自己的核心写
  uint32_t count[classes];
  unsigned running;
  uint64_t spent, calls;                                            // 回调本身用掉的时间
  uint64_t gap;                                                     // 忙的时候最长多久没有回调，正常不超过 10 毫秒的时间片
};
Usage usage[cores], previous[cores];
unsigned period;

void accountUsage(unsigned cpu, unsigned kind, uint64_t now, uint64_t waited, bool switched) {
  Usage &u = usage[cpu];
  if (u.running && now > u.since) {
    u.time[u.running] += now - u.since;
    if (u.running != PERFCONTROL_CLASS_IDLE) u.gap = max(u.gap, now - u.since);
  }
  u.since = now;
  u.running = kind;
  if (switched) u.count[kind]++;
  if (!switched || kind == PERFCONTROL_CLASS_IDLE) return;
  u.wait[kind] += waited;
  u.longest[kind] = max(u.longest[kind], waited);
}

void changed(unsigned cpu, unsigned kind, uint64_t now, uint64_t waited, bool switched) {
  if (cpu >= cores || kind == 0 || kind >= classes) return;
  const uint64_t start = __builtin_arm_rsr64("CNTVCT_EL0");
  accountUsage(cpu, kind, now, waited, switched);
  if (governing) {
    const unsigned d = domainOf(cpu);
    update(d, now, [&](struct governor_domain &state) { return governor_switch(&state, cpu - firstCore[d], loadOf(kind), now); });
  }
  usage[cpu].spent += __builtin_arm_rsr64("CNTVCT_EL0") - start;
  usage[cpu].calls++;
}

void onSwitch(perfcontrol_event, uint32_t cpu, uint64_t now, uint32_t, struct perfcontrol_thread_data *, struct perfcontrol_thread_data *next, struct perfcontrol_cpu_counters *, void *) {
  changed(cpu, next->perfctl_class, now, next->scheduling_latency_at_same_basepri, true);
}

void onUpdate(perfcontrol_event, uint32_t cpu, uint64_t now, uint32_t, struct perfcontrol_thread_data *thread, void *) {
  changed(cpu, thread->perfctl_class, now, 0, false);
}

unsigned microseconds(uint64_t ticks) { return static_cast<unsigned>(ticks * 1000 / millisecond); }

// 100% 是一个核心。wait 是线程可以运行之后排队的时间：平均/最长，微秒
void reportPlacement(uint64_t length) {
  Usage now[cores];
  for (unsigned c = 0; c < cores; c++) {
    now[c] = usage[c];
    const uint64_t time = mach_absolute_time();
    if (now[c].running && time > now[c].since) now[c].time[now[c].running] += time - now[c].since;
    memset(usage[c].longest, 0, sizeof(usage[c].longest));
    usage[c].gap = 0;
  }
  uint64_t spent = 0, calls = 0;
  for (unsigned c = 0; c < cores; c++) { spent += now[c].spent - previous[c].spent; calls += now[c].calls - previous[c].calls; }
  for (unsigned type = 0; type < 2; type++) {
    char text[600];
    int used = 0;
    text[0] = 0;
    for (unsigned k = 1; k < classes; k++) {
      uint64_t time = 0, wait = 0, longest = 0, count = 0;
      for (unsigned c = type * 4; c < type * 4 + 4; c++) {
        time += now[c].time[k] - previous[c].time[k];
        wait += now[c].wait[k] - previous[c].wait[k];
        count += now[c].count[k] - previous[c].count[k];
        longest = max(longest, now[c].longest[k]);
      }
      if (!time && !count) continue;
      used += scnprintf(text + used, sizeof(text) - used, ", %s %llu%%", classNames[k], time * 100 / length);
      if (k == PERFCONTROL_CLASS_IDLE) used += scnprintf(text + used, sizeof(text) - used, " (%llu times)", count);
      else if (count) used += scnprintf(text + used, sizeof(text) - used, " wait %u/%u", microseconds(wait / count), microseconds(longest));
    }
    IOLog("PLACEMENT %s%s\n", type ? "big" : "small", text);
  }
  // 所有核心同时停很久是整台机器停住了（模拟器），只有几个核心停是调度的问题
  auto gap = [&](unsigned c) { return microseconds(now[c].gap) / 1000; };
  IOLog("PLACEMENT callbacks %llu per second, %llu ns each; longest run without one %u %u %u %u, %u %u %u %u ms\n", calls * 1000 / (length / millisecond),
        calls ? spent * 1000000 / millisecond / calls : 0, gap(0), gap(1), gap(2), gap(3), gap(4), gap(5), gap(6), gap(7));
  memcpy(previous, now, sizeof(previous));
}

// 每个域最常用的几档和占的时间、这段时间换档的次数、现在请求的和硬件报告的频率
void reportFrequency(uint64_t length) {
  static uint64_t last[domains][GOVERNOR_ROWS];
  static uint32_t lastChanges[domains], lastChecks[domains];
  for (unsigned d = 0; d < domains; d++) {
    Governed &domain = governed[d];
    uint64_t time[GOVERNOR_ROWS];
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(domain.lock);
    const uint64_t now = mach_absolute_time();
    if (now > domain.since) { domain.time[domain.state.row] += now - domain.since; domain.since = now; }
    memcpy(time, domain.time, sizeof(time));
    const unsigned row = domain.state.row, reduced = domain.state.reduced;
    const uint32_t changes = domain.changes, checks = domain.checks;
    IOSimpleLockUnlockEnableInterrupt(domain.lock, state);
    char text[400];
    int used = 0;
    uint64_t average = 0;
    text[0] = 0;
    for (unsigned r = 0; r < domain.state.rows; r++) {
      const uint64_t part = time[r] - last[d][r];
      average += part * domain.state.mhz[r];
      if (part * 100 / length >= 5) used += scnprintf(text + used, sizeof(text) - used, ", %u: %llu%%", domain.state.mhz[r], part * 100 / length);
    }
    IOLog("FREQUENCY cpu %u-%u average %llu MHz, %u changes, %u decisions%s; asked %u, running %u, reduced %u\n", firstCore[d], firstCore[d] + coreCount[d] - 1, average / length,
          changes - lastChanges[d], checks - lastChecks[d], text, domain.state.mhz[row], cpufreqRunning(d), reduced);
    memcpy(last[d], time, sizeof(time));
    lastChanges[d] = changes;
    lastChecks[d] = checks;
  }
  if (cacheRows) IOLog("FREQUENCY cache asked %u, running %u, %u changes in total; memory %s, %u votes, %u refused\n", cacheTable[cacheRow], cpufreqRunning(cacheDomain), cacheChanges,
                       memoryState(), bandwidth.changes, bandwidth.refused);
}

void report(void *, wait_result_t) {
  uint64_t last = mach_absolute_time();
  for (;;) {
    IOSleep(period * 1000);
    const uint64_t now = mach_absolute_time();
    reportPlacement(now - last);
    if (governing) reportFrequency(now - last);
    last = now;
  }
}

// ---- 空闲 ----
// 这个内核按树莓派 3 编译，以为外设和缓存不一致，每次空闲前都要清空一级缓存（platform_cache_idle_enter）。
// 量一次要多久；LoUIS 不为 0 时连二级缓存也会清空。配合上面的空闲次数就能算出代价
uint64_t cacheLevels[cores], cacheTicks[cores];
void measureFlush(void *) {
  const int cpu = cpu_number();
  if (cpu < 0 || cpu >= static_cast<int>(cores)) return;
  const uint64_t start = __builtin_arm_rsr64("CNTVCT_EL0");
  FlushPoU_Dcache();
  cacheTicks[cpu] = __builtin_arm_rsr64("CNTVCT_EL0") - start;
  cacheLevels[cpu] = __builtin_arm_rsr64("CLIDR_EL1");
}

void logIdleCost() {
  cpu_broadcast_xcall_simple(TRUE, measureFlush, nullptr);
  for (unsigned d = 0; d < domains; d++) {
    const unsigned cpu = firstCore[d];
    if (!isRunning(cpu)) continue;
    LOG("cpu %u %s its cache before every idle: %llu ns, CLIDR %llx, LoUIS %llu", cpu, idle_cache_flush ? "empties" : "would empty", cacheTicks[cpu] * 1000000 / millisecond, cacheLevels[cpu], cacheLevels[cpu] >> 21 & 7);
  }
}

// ---- 大小核 ----
unsigned setting(const char *name) {
  uint64_t value = 0;   // 有的项目是 32 位，有的是 64 位
  size_t size = sizeof(value);
  return kernel_sysctlbyname(name, &value, &size, nullptr, 0) == 0 ? static_cast<unsigned>(value) : 0;
}

// 设备读写的内存必须按地址清缓存。内核原来对大块内存改为清空整个缓存，那只对当前核心有效，见 dma-clean-by-address.patch。
// 这里只清一行，但声明后面还有 64 MiB；结果不为 0 说明内核走了清空整个缓存的路
void checkDmaClean() {
  alignas(64) static uint8_t line[64];
  const addr64_t physical = ml_vtophys(reinterpret_cast<vm_offset_t>(line));
  unsigned flush = 0, store = 0;
  dcache_incoherent_io_flush64(physical, sizeof(line), 64u << 20, &flush);
  dcache_incoherent_io_store64(physical, sizeof(line), 64u << 20, &store);
  LOG("large DMA buffers: flush %s, store %s", flush ? "only empties this core" : "by address", store ? "only empties this core" : "by address");
}

void logTopology() {
  const ml_topology_info_t *topology = ml_get_topology_info();
  for (unsigned i = 0; i < topology->num_clusters; i++) {
    const ml_topology_cluster_t &cluster = topology->clusters[i];
    LOG("cluster %u: type %c, %u cores from cpu %u", cluster.cluster_id, cluster.cluster_type == CLUSTER_TYPE_E ? 'E' : cluster.cluster_type == CLUSTER_TYPE_P ? 'P' : '?', cluster.num_cpus,
        cluster.first_cpu_id);
  }
  LOG("applications see %u performance levels: %u cores with %u KiB L2, %u cores with %u KiB L2", setting("hw.nperflevels"), setting("hw.perflevel0.logicalcpu"),
      setting("hw.perflevel0.l2cachesize") / 1024, setting("hw.perflevel1.logicalcpu"), setting("hw.perflevel1.l2cachesize") / 1024);
}

// 小核到大核这条边。权重是两边排队时间要相差多少微秒才搬，大核有空闲时内核不看权重。
// 取最大值，就只借空闲的大核：试过与反方向相同的 64，全部核心都忙时后台线程会占去大核四分之一的时间
void allowSharing(bool allowed) {
  sched_clutch_edge edges[4] = {};
  bool chosen[4] = {false, true, false, false};
  edges[1].sce_migration_allowed = edges[1].sce_steal_allowed = allowed;
  edges[1].sce_migration_weight = allowed ? UINT32_MAX : 0;
  sched_perfcontrol_edge_matrix_set(edges, chosen, 0, 2);
}

void logEdges() {
  sched_clutch_edge edges[4] = {};
  bool all[4] = {true, true, true, true};
  sched_perfcontrol_edge_matrix_get(edges, all, 0, 2);
  LOG("small to big: move %u steal %u weight %u; big to small: move %u steal %u weight %u", edges[1].sce_migration_allowed, edges[1].sce_steal_allowed, edges[1].sce_migration_weight,
      edges[2].sce_migration_allowed, edges[2].sce_steal_allowed, edges[2].sce_migration_weight);
}

// 内核在所有核心启动后才设好默认值，要在那之后改
bool schedulerReady() {
  for (int i = 0; i < 60; i++, IOSleep(500)) {
    sched_clutch_edge edges[4] = {};
    bool all[4] = {true, true, true, true};
    sched_perfcontrol_edge_matrix_get(edges, all, 0, 2);
    if (edges[2].sce_migration_allowed) return true;
  }
  return false;
}

void shareCores() {
  uint32_t level = 0, rounds = 0;
  PE_parse_boot_argn("gts7l-sched", &level, sizeof(level));
  PE_parse_boot_argn("gts7l-sched-test", &rounds, sizeof(rounds));
  if (!level && !rounds) return;   // 不改设置就不碰内核的调度数据
  // 内核只为启动过核心的集群建立调度数据，读另一个集群的会访问空指针
  if (!(runningCores & 0x0f) || !(runningCores & 0xf0)) return LOG("one core type is not running, sharing stays as it is");
  const bool ready = schedulerReady();
  logEdges();
  if (!ready) return LOG("the scheduler does not separate the core types, nothing changed");
  for (uint32_t i = 0; i < 2 * rounds; i++) {
    allowSharing(i & 1);
    schedulerTest(i & 1 ? "small cores may share" : "small cores keep their work");
  }
  allowSharing(level != 0);
  logEdges();
}
}  // namespace

// 温控要求让出几档。没有接管频率时返回 false，但要记住，接管时继续用
bool performanceReduce(unsigned rows) {
  reducedRows = rows;
  if (!governing) return false;
  for (unsigned d = 0; d < domains; d++) {
    const uint64_t now = mach_absolute_time();
    update(d, now, [&](struct governor_domain &state) { state.reduced = rows; return governor_check(&state, now); });
  }
  return true;
}

// 手指在屏幕上移动时调用，处理触摸的线程还没有运行就先升频
extern "C" void gts7l_performance_touch(void) {
  if (!governing) return;
  for (unsigned d = 0; d < domains; d++) {
    const uint64_t now = mach_absolute_time();
    update(d, now, [&](struct governor_domain &state) { return governor_touch(&state, now); });
  }
}

// 所有核心都运行之后，在单独的线程里调用
extern "C" void gts7l_performance_start(void) {
  clock_interval_to_absolutetime_interval(1, kMillisecondScale, &millisecond);
  cpu_broadcast_xcall_simple(TRUE, markRunning, nullptr);
  LOG("running cores %02x", runningCores);
  logTopology();
  PE_parse_boot_argn("gts7l-placement", &period, sizeof(period));
  if (period) { logIdleCost(); checkDmaClean(); }
  const bool govern = startGovernor();
  if (!govern && !period) return shareCores();
  // 一直空闲的核心没有回调，先当作空闲
  for (unsigned c = 0; c < cores; c++)
    if (isRunning(c)) { usage[c].running = PERFCONTROL_CLASS_IDLE; usage[c].since = mach_absolute_time(); }
  static struct sched_perfcontrol_callbacks callbacks = {.version = SCHED_PERFCONTROL_CALLBACKS_VERSION_CURRENT, .csw = onSwitch, .state_update = onUpdate};
  sched_perfcontrol_register_callbacks(&callbacks, 0);
  __atomic_store_n(&governing, govern, __ATOMIC_RELEASE);
  if (govern) performanceReduce(reducedRows);   // 第一次决定，同时启动定时器
  thread_t thread;
  if (period && kernel_thread_start(report, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
  shareCores();
  climb();
}
