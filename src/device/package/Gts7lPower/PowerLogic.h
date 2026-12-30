// 电量计、按键、时钟、温度、状态记录和关机的规则，不访问硬件
//
// 电量计是 MAX77705 里的 MAX17xxx 系列，寄存器 16 位，低字节在前。换算系数来自三星内核的 max77705_fuelgauge.c：
// 设备树 fuelgauge,fg_resistor = 5，相当于 2 毫欧的取样电阻，电流每格 1.5625 µV / 2 mΩ = 0.78125 mA。
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- 电池 ----

enum { FUEL_ADDRESS = 0x36, FUEL_SOC = 0x06, FUEL_TEMPERATURE = 0x08, FUEL_VOLTAGE = 0x09, FUEL_CURRENT = 0x0A, FUEL_CYCLES = 0x17 };
enum { CHARGER_ADDRESS = 0x69, CHARGER_INPUT_OK = 0xB2, CHARGER_CONNECTED = 1 << 6 };   // 读 0xB2 没有副作用，不要读 0xB0（会清除中断）

struct battery_state {
  int percent;          // 1 到 100；battery_track 确认耗尽时改成 0
  int raw;              // 没有取整的电量，每格 1/256 %
  int millivolts;
  int milliamps;        // 充电为正
  int tenths;           // 温度，0.1 摄氏度
  int cycles;
};

// 把寄存器换算成状态。数值不合理时返回 false，不能交给系统：电量报成 0 会让系统关机
bool battery_decode(uint16_t soc, uint16_t temperature, uint16_t voltage, uint16_t current, uint16_t cycles, struct battery_state *state);

// 要连着看几次读数才能下的结论。每读到一次有效的数据调用一次，只有一次异常时不改变
//   - 接着电源不等于在充电：用电比充电器给的多时，电量仍在减少；
//   - 电量耗尽：看电量计的原始读数和电压，不看取整后的百分比。阈值是三星设备树里的 sw_v_empty_voltage 和 sw_v_empty_recover_voltage
//   - 每 10 秒读一次。两次有效的读数隔得太久就不算连续，从头数起
enum { BATTERY_READINGS = 3, BATTERY_NOISE = 50, BATTERY_EMPTY = 3200, BATTERY_NOT_EMPTY = 3480, BATTERY_STALE = 35 };   // 次、毫安、毫伏、毫伏、秒
struct battery_tracker {
  bool connected, charging;
  unsigned against, empty;   // 与现在的结论相反、已经耗尽的读数连续有几次
  uint32_t last;             // 上一次有效的读数是开机多少秒时
};
void battery_track(struct battery_tracker *tracker, struct battery_state *state, bool connected, uint32_t second);

// 电量报成 0 表示已经耗尽而且还在放电，系统应当自己关机。它一直没有动时由内核来关，不等到电池撑不住突然断电
enum { BATTERY_PATIENCE = 120, BATTERY_AGAIN = 30 };   // 秒
struct battery_guard { bool empty; uint32_t due; };
// 每次读到电量时调用。返回 true 时应当请求关机。请求可能没有成功，所以只要电池仍然耗尽、系统又没有开始关机，
// 每 BATTERY_AGAIN 秒再请求一次。stopping 表示系统已经在关机，之后由关机自己的期限负责
bool battery_must_stop(struct battery_guard *guard, int percent, uint32_t second, bool stopping);

// 关机停住时还能不能再等。read 是 state 在多少秒之前读到的，负数表示从来没有读到；太久以前的不能当作现在的
enum battery_supply { SUPPLY_UNKNOWN, SUPPLY_FINE, SUPPLY_ENDING };
enum { SUPPLY_LOW = 2, SUPPLY_OLD = 30 };                          // 百分之几以下算快没电；多少秒以前的读数不能再证明有电，正常每 10 秒读一次
enum battery_supply battery_supply(const struct battery_state *state, bool powered, int read);

// 模拟器用的电量：从 21% 开始每步减 1，到 12% 时接上电源升 3%，再拔掉，一直用到 0
void battery_script(unsigned step, struct battery_state *state, bool *connected);

// ---- 充电 ----

// 只读。充电芯片的 0xB2 到 0xC3，和接口芯片的 0x06 到 0x0D；接口的 0x02 到 0x05 读了会清除中断，不要读。
// 换算方法来自三星内核的 max77705_charger.c 和 max77705.h
enum { CHARGER_FIRST = 0xB2, CHARGER_COUNT = 18, PORT_ADDRESS = 0x25, PORT_FIRST = 0x06, PORT_COUNT = 8 };
struct charger_state {
  bool connected;       // 有外接电源
  bool enabled;         // 充电开关打开
  bool watchdog;        // 芯片的看门狗开着：80 秒没有清零，芯片就停止充电
  bool expired;         // 已经因此停止
  int phase;            // 芯片报告的阶段：1 恒流，2 恒压，3 收尾，4 充满，8 关闭，10 过热
  int input, charge, cutoff;   // 输入电流上限、充电电流上限（毫安）、截止电压（毫伏）
  int offered;          // 接口另一端说它最多能给多少毫安，不知道时按 500
};
void charger_decode(const uint8_t chip[CHARGER_COUNT], const uint8_t port[PORT_COUNT], struct charger_state *state);

// 应当怎样充电。限制都取自三星设备树里这块电池的数据：
//   - 0 到 50 摄氏度之间才充电，停下以后回到 2 到 48 度才继续；
//   - 5 度以下最多 750 mA，15 度以下 1850 mA，42 度以上 2750 mA，这几种情况都只充到 4150 mV；其余时候 3150 mA；
//   - 满 300、400、700、1000 次循环以后，截止电压从 4380 mV 逐级降低；
//   - 芯片报告充满就停，低于 98% 再继续：芯片自己的重新充电关着，也不必一直顶在最高电压；
//   - 输入电流不超过接口另一端声明的，没有接电源时先放回 500 mA，下一个电源可能给不了那么多。
struct charge_plan {
  int band;                    // 温度在哪一段，0 和 5 不充电，3 是正常。开始时是 3
  bool on, full;
  int input, charge, cutoff;
};
enum { CHARGE_NORMAL = 3, CHARGE_AGAIN = 98 };
void charge_update(struct charge_plan *plan, const struct charger_state *charger, const struct battery_state *battery);

// 为此要写的寄存器，按顺序写，已经相同的不写，最多 CHARGE_WRITES 个。芯片的看门狗总是打开，最后一个总是给它清零：
// 这里一旦不再读电池、不再写，芯片 80 秒后自己停止充电。正在给别的设备供电，或者用途不明时返回 0，什么都不要写
enum { CHARGE_WRITES = 6 };
struct charge_write { uint8_t at, mask, value; };
unsigned charge_writes(const struct charge_plan *plan, const uint8_t chip[CHARGER_COUNT], struct charge_write writes[CHARGE_WRITES]);

// ---- 按键 ----

// 按键去抖：连续两次读到相同的值才算数。有变化时返回 true，*stable 是新的状态
enum { BUTTON_MISSES = 25 };
struct button_filter { uint8_t last, stable, misses; };
bool buttons_changed(struct button_filter *filter, uint8_t sample, uint8_t *stable);
// 这一次没有读到。连续半秒读不到时不知道按键是不是还按着，当作松开，免得一直按住电源键
bool buttons_missed(struct button_filter *filter, uint8_t *stable);

// ---- 时钟 ----

// 计数器的四个字节不是同时读出的，连续两次读成功并且相同才算数。试几次都不行时返回 false，这时不能设置时间
typedef bool (*clock_reader)(void *context, uint32_t *counter);
bool clock_counter(clock_reader read, void *context, uint32_t *counter);
// 时钟计数加上偏移得到 UTC 秒数。结果不在 2026 到 2099 年之间时返回 0
uint64_t clock_seconds(uint32_t counter, uint32_t offset);

// ---- 温度 ----

// 温度传感器的状态寄存器换算成 0.1 摄氏度。数值无效时返回 INT32_MIN
int temperature_decode(uint32_t status);

// 过热保护：根据最热处的温度，决定从最高频率往下降几档。85 度以上每次多降一档，75 度以下每次恢复一档
int throttle_rows(int rows, int hottest, int limit);

// 每秒调用一次，返回处理器要降几档。温度无效时传 INT32_MIN。
// 处理器、图形核心和其他部分在同一块芯片上，哪里热都可以从处理器降起。处理器的温度读不到时不恢复，连续几次读不到就先降一半
enum { THROTTLE_BLIND = 5 };
struct throttle { int rows; unsigned blind; int gpu; };   // blind：处理器的温度连续几次读不到；gpu：图形核心现在降几档
int throttle_step(struct throttle *throttle, int cpu, int gpu, int other, int limit);
// 图形核心过热时先降它自己，返回要降几档，阈值同上。limit 是最多能降几档，降不了时是 0。每秒在 throttle_step 之前调用一次
int throttle_gpu(struct throttle *throttle, int gpu, int limit);

// 下一次采样的时刻。按固定的时刻走，采样本身用掉的时间不会累积；已经错过的不补
uint64_t next_tick(uint64_t due, uint64_t now, uint64_t period);

// ---- 状态记录 ----

// 记录先放在内存里，由另一个线程写进文件，磁盘再慢也不耽误温控。放满时丢掉最旧的：查断电的原因时最新的最有用。
// 不带锁，由调用者保证同一时刻只有一个线程在用
enum { HEALTH_SAMPLES = 64 };
struct health_sample {
  uint32_t second, battery_age;   // 开机多少秒时；电池的数据是多少秒之前读到的
  int cpu, gpu, other, reduced;
  struct battery_state battery;
  bool powered;
};
struct health_ring {
  struct health_sample samples[HEALTH_SAMPLES];
  uint64_t first, next, lost;     // 第 first 到 next - 1 条还没有写进文件；lost 是没有写就丢掉的条数
};
void health_push(struct health_ring *ring, const struct health_sample *sample);
// 抄出还没有写的，最多 most 条。返回条数，*from 是其中第一条的序号
unsigned health_peek(const struct health_ring *ring, struct health_sample *out, unsigned most, uint64_t *from);
// 从 from 起的 count 条已经写好
void health_written(struct health_ring *ring, uint64_t from, unsigned count);

// ---- 收回 ----

// 一个线程反复使用某样东西（文件、总线通道），关机时由另一个线程收回。使用者每次先 lease_enter，返回 false 时不能再用；用完 lease_leave。
// 收回的一方先 lease_close，等到 lease_idle 返回 true，对方就不在用、以后也不会再用。两边都不持有锁，等待可以有期限
struct lease { bool closed, busy; };
bool lease_enter(struct lease *lease);
void lease_leave(struct lease *lease);
void lease_close(struct lease *lease);
bool lease_idle(const struct lease *lease);

// ---- 关机 ----

// PM8150 的 PON 外设里只会写的三个寄存器，说明见 PowerOff.cpp
enum { PON_CONTROL = 0x5a, PON_ENABLE = 0x5b, PON_SPARE = 0x8f };
enum { PON_ENABLED = 0x80, PON_KINDS = 0x0f, PON_CUT_POWER = 4, PON_RECOVERY = 1 };

struct pon {
  bool (*read)(uint8_t at, uint32_t *value);
  void (*write)(uint8_t at, uint32_t value);   // 不报告成败，写成没有由读回的值判断
  void (*wait)(unsigned microseconds);
};

// 放开 PS_HOLD 之后会怎样，以最后读回的值为准
enum pon_result {
  PON_UNTOUCHED,        // 读不到原来的值，什么都没有写
  PON_CUTS,             // 断电
  PON_RESTARTS,         // 没有改成，仍然是重新启动
  PON_DISABLED,         // 没有打开，放开 PS_HOLD 不起作用
  PON_UNKNOWN,          // 写了，但读不到结果
};
enum pon_result pon_cut_power(const struct pon *pon);

// 清除“下次进 recovery”的标记，别的标记不动
enum pon_mark { PON_MARK_UNKNOWN, PON_MARK_OTHER, PON_MARK_CLEARED, PON_MARK_KEPT };   // 读不到、不是我们的、清掉了、没有清掉
enum pon_mark pon_forget_recovery(const struct pon *pon, uint32_t *before);

#ifdef __cplusplus
}
#endif
