// 一个传感器的全部数据。识别号、上电顺序和寄存器表由 sensors.py 在编译时从平板自己的厂商文件里读出，仓库里没有；接线来自设备树
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

struct sensor_write { uint16_t address, value; uint8_t bytes; uint8_t delay_ms; };       // bytes：1 或 2

// 厂商文件里的编号。12 在 Linux 里没有对应的名字，按数值和顺序看是复位引脚
enum sensor_power_kind { SENSOR_CLOCK = 0, SENSOR_ANALOG = 1, SENSOR_DIGITAL = 2, SENSOR_IO = 3, SENSOR_RESET = 12 };
struct sensor_power { uint8_t kind, level, delay_ms; };

struct sensor {
  const char *name;
  uint16_t id;                              // 寄存器 0 的内容
  uint8_t slave;                            // 7 位地址
  // 接线（设备树的 qcom,cam-sensor 节点）
  uint8_t controller, master, phy;          // CCI 控制器和它的哪一路，CSIPHY
  uint8_t clock, clock_pin, reset_pin, analog_pin, io_pin;
  uint8_t position;                         // enum camera_position
  // 画面
  uint8_t lanes, settle, bayer, margin;     // settle：CSIPHY 等待高速信号稳定的计数；margin：曝光至少比总行数少这么多
  uint16_t width, height, line_length, frame_lines, frame_lines_30;   // frame_lines_30：降到每秒 30 帧时的总行数
  uint32_t line_ns, lane_mbps;
  uint16_t gain_max;                        // 以 32 为 1 倍
  const struct sensor_power *on, *off;
  const struct sensor_write *setup, *mode, *start, *stop;
  uint8_t on_count, off_count, start_count, stop_count;
  uint16_t setup_count, mode_count;
};
extern const struct sensor camera_sensors[];
extern const unsigned camera_sensor_count;  // 没有厂商文件时是 0

// 三星传感器共同的寄存器
enum sensor_register { SENSOR_ID = 0x0000, SENSOR_HOLD = 0x0104, SENSOR_EXPOSURE = 0x0202, SENSOR_GAIN = 0x0204, SENSOR_FRAME_LINES = 0x0340,
                       SENSOR_TEST_PATTERN = 0x0600 };
#ifdef __cplusplus
}
#endif
