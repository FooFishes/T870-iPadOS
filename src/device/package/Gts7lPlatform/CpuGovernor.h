// 处理器调频的决策，不访问硬件。时间都是系统计数器的读数，它的速度与处理器频率无关
//
// 每个频率域一份状态。处理器切换线程时告诉它换成了哪一类线程，它给出应该用的档位，以及最迟什么时候再来问一次。
//   高优先级线程（界面、实时）一运行就升到“交互”档；最近一帧里它的工作量要能在 2 毫秒内做完，做不完就继续升
//   其他线程按最近一个窗口的占用率升，留四分之一的余量
//   降档先等 40 毫秒（约 5 帧），再逐步降；整个域都空闲时直接降到最低，之后不再需要定时器
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum governor_load { GOVERNOR_IDLE, GOVERNOR_LOW, GOVERNOR_NORMAL, GOVERNOR_HIGH };
enum { GOVERNOR_CORES = 4, GOVERNOR_ROWS = 40 };

struct governor_core {
  enum governor_load running;
  bool full;                    // 上一个窗口几乎没有空闲
  uint32_t rate;                // 上一个窗口平均用掉的 MHz
  uint64_t since, busy, work;   // 记账到什么时候；这个窗口里忙的时间和工作量（MHz × 计数）
  uint64_t high[2];             // 这个和上一个窗口里高优先级线程的工作量
};

struct governor_domain {
  uint16_t mhz[GOVERNOR_ROWS];
  unsigned rows, cores, row, interactive;
  unsigned background;          // 只有后台线程时最多用到哪一档。默认最高档
  unsigned reduced;             // 过热时最高档往下让几档
  uint64_t millisecond, window, hold, touched;
  struct governor_core core[GOVERNOR_CORES];
};

// mhz 从低到高。interactive 是交互档至少要有的频率。开始时停在最高档
void governor_init(struct governor_domain *domain, const uint16_t *mhz, unsigned rows, unsigned cores, unsigned interactive, uint64_t millisecond, uint64_t now);

// 下面三个函数更新 domain->row，返回下一次调用 governor_check 的时间，0 表示不需要
uint64_t governor_switch(struct governor_domain *domain, unsigned core, enum governor_load load, uint64_t now);
uint64_t governor_touch(struct governor_domain *domain, uint64_t now);   // 手指或笔在屏幕上，线程还没开始处理就先升
uint64_t governor_check(struct governor_domain *domain, uint64_t now);

// 处理器在 mhz 时三级缓存至少要多少 MHz
unsigned governor_cache_mhz(bool big, unsigned mhz);
// 大核在 mhz 时是否需要最高的内存带宽
bool governor_wants_memory(unsigned mhz);
// 表里第一个不低于 mhz 的档位
unsigned governor_row(const uint16_t *table, unsigned rows, unsigned mhz);

// 内存带宽分两档。请求要等硬件确认，可能失败：失败后隔一段时间再试，间隔逐次变长。
// 连续失败 GOVERNOR_MEMORY_TRIES 次后，每 GOVERNOR_MEMORY_PROBE 毫秒才试一次：负载不变时也要能发现硬件恢复了，又不能一直密集地请求。
// 这期间需要改变时提前再试，仍然不比最长的间隔更密
enum governor_memory_level { GOVERNOR_MEMORY_UNKNOWN, GOVERNOR_MEMORY_SLOW, GOVERNOR_MEMORY_FAST };
enum { GOVERNOR_MEMORY_TRIES = 8, GOVERNOR_MEMORY_PROBE = 30000 };
struct governor_memory {
  enum governor_memory_level confirmed;   // 硬件最后确认的。请求失败后是 UNKNOWN：可能一部分已经改变
  bool unusable;
  unsigned failures;                      // 连续失败的次数
  uint64_t millisecond, retry;            // 在 retry 之前不再请求
  unsigned changes, refused;              // 累计
  // 由使用者提供：大核现在是否需要；请求一次，1 成功，0 没有成功，-1 这台机器不能用；计数器的读数
  bool (*wanted)(void);
  int (*request)(bool fast);
  uint64_t (*clock)(void);
};
// 需要的档位是否已经得到确认。可以在中断里调用
bool governor_memory_settled(const struct governor_memory *memory);
// 请求到需要和硬件一致为止。会等硬件，只能在线程里调用，同一时间只能有一个。返回应当在什么时候再来，0 表示不需要
uint64_t governor_memory_run(struct governor_memory *memory);

#ifdef __cplusplus
}
#endif
