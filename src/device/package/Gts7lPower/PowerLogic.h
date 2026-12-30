// 电量计、按键和时钟的换算规则，不访问硬件
//
// 电量计是 MAX77705 里的 MAX17xxx 系列，寄存器 16 位，低字节在前。换算系数来自三星内核的 max77705_fuelgauge.c：
// 设备树 fuelgauge,fg_resistor = 5，相当于 2 毫欧的取样电阻，电流每格 1.5625 µV / 2 mΩ = 0.78125 mA。
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { FUEL_ADDRESS = 0x36, FUEL_SOC = 0x06, FUEL_TEMPERATURE = 0x08, FUEL_VOLTAGE = 0x09, FUEL_CURRENT = 0x0A, FUEL_CYCLES = 0x17 };
enum { CHARGER_ADDRESS = 0x69, CHARGER_INPUT_OK = 0xB2, CHARGER_CONNECTED = 1 << 6 };   // 读 0xB2 没有副作用，不要读 0xB0（会清除中断）

struct battery_state {
  int percent;          // 1 到 100
  int millivolts;
  int milliamps;        // 充电为正
  int tenths;           // 温度，0.1 摄氏度
  int cycles;
};

// 把寄存器换算成状态。数值不合理时返回 false，不能交给系统：电量报成 0 会让系统关机
bool battery_decode(uint16_t soc, uint16_t temperature, uint16_t voltage, uint16_t current, uint16_t cycles, struct battery_state *state);

// 按键去抖：连续两次读到相同的值才算数。有变化时返回 true，*stable 是新的状态
struct button_filter { uint8_t last, stable; };
bool buttons_changed(struct button_filter *filter, uint8_t sample, uint8_t *stable);

// 时钟计数加上偏移得到 UTC 秒数。结果不在 2026 到 2099 年之间时返回 0
uint64_t clock_seconds(uint32_t counter, uint32_t offset);

// 温度传感器的状态寄存器换算成 0.1 摄氏度。数值无效时返回 INT32_MIN
int temperature_decode(uint32_t status);

// 过热保护：根据最热的处理器温度，决定从最高频率往下降几档。85 度以上每次多降一档，75 度以下每次恢复一档
int throttle_rows(int rows, int hottest, int limit);

#ifdef __cplusplus
}
#endif
