// 手写笔和保护壳的规则，不访问硬件：解释 WACOM W9021 的数据包，换算成屏幕上的位置和倾角，编成 HID 报告。
//
// 数据包的格式和坐标的转换方法来自三星公开的内核源码 drivers/input/wacom。坐标的范围以芯片报告的为准：本机设备树
// 里的 max_coords 与芯片不同，而且没有 use_dt_coord，三星的驱动这时也不用它。
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  PEN_ADDRESS = 0x56,                           // 0x09 是芯片烧写固件时的地址，不能使用
  PEN_QUERY_SIZE = 31, PEN_PACKET_SIZE = 17,    // 直接读，不用先写寄存器号
  PEN_COMMAND_STOP = 0x30, PEN_COMMAND_START = 0x31, PEN_COMMAND_LEAVE_SURVEY = 0x2D,
  PEN_PIXEL = 10, PEN_WIDTH = 1600 * PEN_PIXEL, PEN_HEIGHT = 2560 * PEN_PIXEL,   // 交给系统的坐标，每个像素 10 个单位
  PEN_PRESSURE = 0xFFF, PEN_TILT = 63, PEN_DISTANCE = 0xFF,
  PEN_REPORT_SIZE = 8, COVER_REPORT_SIZE = 1,
  PEN_GRAMS = 500, PEN_HOVER = 12,              // 交给系统的最大压力（克）和悬停高度（毫米），与 Apple Pencil 相同
};

struct pen_info {
  uint16_t x, y, pressure, firmware;
  uint8_t chip, tilt_x, tilt_y, distance;
};
bool pen_parse_info(const uint8_t data[PEN_QUERY_SIZE], struct pen_info *info);
// 范围是否像这块 11 英寸 16:10 的屏幕。芯片的单位是 0.01 毫米
bool pen_usable(const struct pen_info *info);

// 芯片坐标的最大值。传感器横放，和竖屏差 90 度，x 是长边
struct pen_range { uint16_t x, y; };

// 位置以屏幕左上角为原点，横向 0 到 PEN_WIDTH，纵向 0 到 PEN_HEIGHT。
// 倾角的单位是度，笔尾向右、向下倾斜为正
struct pen_sample {
  bool near, tip, button, eraser;
  uint16_t x, y, pressure;
  int8_t tilt_x, tilt_y;
  uint8_t distance;
};

enum pen_packet { PEN_OTHER, PEN_COORDINATES, PEN_GONE, PEN_COVER_CLOSED, PEN_COVER_OPEN };
enum pen_packet pen_parse_packet(const uint8_t data[PEN_PACKET_SIZE], const struct pen_range *range, struct pen_sample *sample);

struct pen_tracker {
  struct pen_range range;                       // 使用前要填好，为 0 时不接受坐标
  struct pen_sample now;
  uint64_t seen;                                // 上一个坐标包的时间，毫秒
  bool first;                                   // 刚靠近时的第一个坐标不准，要丢掉
};
// 返回 true 时 tracker->now 是要交给系统的新状态
bool pen_update(struct pen_tracker *t, const uint8_t data[PEN_PACKET_SIZE], uint64_t now);
// 笔还在附近却很久没有数据时，当作已经离开。返回值的含义同上
bool pen_expire(struct pen_tracker *t, uint64_t now);

// 熄屏时停下，亮屏时工作。芯片应答了命令才算数；没有应答时不知道它收到没有，隔一会儿再发，一次比一次久，直到应答为止。
// 要求变了就马上重新开始。全部为 0 时表示还不知道芯片的状态
enum { PEN_RETRY_FIRST = 50, PEN_RETRY_LAST = 1600 };   // 毫秒
enum { PEN_DEAF = 8 };                          // 同一个要求连着这么多次没有应答，约 5 秒，要断电重来
struct pen_power {
  bool running, sure;                           // 芯片最后一次应答时的状态；之后没有命令失败过
  bool asked;                                   // 上一条命令要求的状态
  uint32_t failures;                            // 连续失败的次数
  uint64_t retry;                               // 失败以后最早什么时候再发
};
// 现在要发的命令，0 表示不用发
uint8_t pen_power_command(const struct pen_power *p, bool wanted, uint64_t now);
void pen_power_answer(struct pen_power *p, bool wanted, bool answered, uint64_t now);

// 芯片认不出来、连着读不出来或者不应答命令时关掉供电，以后每次亮屏重新识别一次。连着 PEN_RESCUES 次都不行就不再试；
// 救活以后又工作了 PEN_STEADY 毫秒，重新计数。开始时全部为 0。
// 开机时总线、供电或者 HID 可能只是来得晚，那时屏幕一直亮着，等不到下一次亮屏，所以另外补探 PEN_PROBES 次，屏幕黑着时不探。
//
// 有一种情况发现不了：芯片应答命令，却不再扫描，中断引脚一直是高的。笔离得远时也完全是这样，两只引脚和总线上都没有区别；
// 停着的芯片不一定回答读取，运行时读到的又是坐标，没有查过能证明“正在扫描”的命令。所以不去猜，也不为此定时唤醒总线，
// 只在熄屏时记下亮屏期间收到多少个包，用笔写过字却是 0 时，日志里看得出来
enum { PEN_RESCUES = 5, PEN_STEADY = 60000, PEN_PROBES = 4 };   // 补探在第一次失败以后 2、5、15、60 秒
// changes 是屏幕亮灭一共变了几次，奇数表示现在熄着。只看现在是亮是灭，会漏掉等待期间熄灭又亮起的一次
struct pen_rescue {
  uint32_t woken;                               // 屏幕第几次亮起时已经试过，或者不用试
  unsigned tries;                               // 亮屏时连着试过几次
  unsigned probes;                              // 还剩几次补探
  uint64_t failed;                              // 开机时第一次失败的时间
};
// 刚关掉供电。atOnce 为真时这次亮屏就试，不等下一次；worked 是这之前工作了多久
void pen_rescue_lost(struct pen_rescue *r, uint32_t changes, bool atOnce, uint64_t worked);
void pen_rescue_boot(struct pen_rescue *r, uint64_t now);                  // 开机时就没有成功，安排补探
bool pen_rescue_due(struct pen_rescue *r, uint32_t changes, uint64_t now); // 现在该试时返回 true，算作一次
uint32_t pen_rescue_wait(const struct pen_rescue *r, uint32_t changes, uint64_t now);   // 不该试时，最多等多少毫秒再问；0 表示等屏幕变化就行
bool pen_rescue_over(const struct pen_rescue *r);                          // 次数都用完了

extern const uint8_t pen_descriptor[], cover_descriptor[];
extern const size_t pen_descriptor_size, cover_descriptor_size;
void pen_encode(const struct pen_sample *sample, uint8_t report[PEN_REPORT_SIZE]);

// 系统要的方向，都是 16.16 定点数，单位弧度：zenith 是笔杆偏离垂直方向的角度，azimuth 是笔尾指向的方向，
// 从屏幕右方起逆时针为正
struct pen_direction { int32_t zenith, azimuth; };
struct pen_direction pen_direction(int tilt_x, int tilt_y);
int32_t pen_grams(uint16_t pressure);           // 16.16 定点数，单位克
int32_t pen_height(uint8_t distance);           // 16.16 定点数，单位毫米

// 写进日志的摘要，用来核对用户的操作。只记大小，不记位置，否则能从日志里看出写了什么
struct pen_summary {
  unsigned hovering, drawing, strokes, clicks;     // 从靠近到离开：悬停和接触的数据个数，落笔和按侧键的次数
  unsigned points;                                 // 以下属于当前这一笔，落笔时重新开始
  uint16_t pressure, left, right, top, bottom;     // 最大压力，经过的范围
  int8_t tilt_x, tilt_y;                           // 倾斜最大时的倾角
  bool down, pressed;
};
void pen_summarise(struct pen_summary *s, const struct pen_sample *now);

// 演示用的一笔：先悬停，再从一点画到另一点，压力由轻到重再变轻，最后离开。step 从 0 起，返回 false 表示已经画完
enum { STROKE_HOVER = 12 };
bool pen_stroke(struct pen_sample *sample, int step, int steps, const uint16_t from[2], const uint16_t to[2]);

// 保护壳：磁铁靠近时引脚变低。状态保持 40 毫秒不变才算数，合上或打开时返回 true
struct cover_tracker { bool closed, candidate; uint64_t since; };
bool cover_update(struct cover_tracker *t, bool closed, uint64_t now);

#ifdef __cplusplus
}
#endif
