// 交给系统的 HID 报告：触摸屏和按键各一份描述符，以及把手指数据编成报告的规则。不访问硬件
//
// 系统的 IOHIDEventDriver 为描述符里的每个 Finger 集合建立一个触点。几条由它的行为决定的规则：
//   - 触摸屏集合（用法 0x0D/4）会被标记为内置主屏；
//   - 有 Untouch 元素时，同一份报告里的手指合成一个事件，否则每根手指单独成一个事件；
//   - Touch Valid 为 0 的触点当作手掌，所以始终置 1；
//   - 手指抬起时要再报一次，两个标志都为 0，坐标保持最后的位置；
//   - 报告里没有“来自屏幕边缘”的标记，系统的边缘手势（回主屏幕、控制中心）却要靠它，由驱动另外加到事件上。
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "Nt36523.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
  TOUCH_WIDTH = 1600, TOUCH_HEIGHT = 2560,        // 竖屏，与帧缓冲的方向相同
  TOUCH_REPORT_SIZE = 6 * NVT_CONTACTS,
  // 按键报告只有 1 字节
  BUTTON_HOME = 1, BUTTON_POWER = 2, BUTTON_VOLUME_UP = 4, BUTTON_VOLUME_DOWN = 8,
};

extern const uint8_t touch_descriptor[], button_descriptor[];
extern const size_t touch_descriptor_size, button_descriptor_size;

struct touch_tracker {
  struct { uint8_t down, edge; uint16_t x, y; } fingers[NVT_CONTACTS];   // edge：这次触摸是从屏幕边缘开始的
};

// 用一帧手指数据更新状态并编成报告。没有任何变化时返回 0，不需要发送
int touch_encode(struct touch_tracker *tracker, const struct nvt_contact *contacts, int count, uint8_t report[TOUCH_REPORT_SIZE]);

// 笔在屏幕附近时，手掌也会碰到屏幕。这时已有的和新来的触点都不算数，直到它们离开屏幕
// 断流以后不知道手掌还在不在：编号可能已经换给了一根手指。恢复后的第一帧里，还停在原处附近的才仍当作手掌
enum { PALM_MOVED = 150 };                        // 像素，约 1.4 厘米
struct palm_filter {
  unsigned rejected;                              // 第 i 位对应编号为 i 的触点
  bool lost;                                      // 中间断过，下一帧要核对位置
  struct { uint16_t x, y; } at[NVT_CONTACTS];     // 被忽略的触点最后在哪里
};
// 把留下的触点写进 kept，返回个数
int palm_reject(struct palm_filter *p, const struct nvt_contact *contacts, int count, bool pen_near, struct nvt_contact kept[NVT_CONTACTS]);
// 断流时调用
void palm_lost(struct palm_filter *p);
// 已经报告过的触点变成手掌时，要先报告“取消”，否则接下来的抬起会被当成点按。没有要取消的触点时返回 0
int touch_cancel(const struct touch_tracker *tracker, unsigned rejected, uint8_t report[TOUCH_REPORT_SIZE]);

// 芯片只在触点变化时发中断，每一帧都是全部触点的快照。抬起的那一帧没有读到或者不合理时，之后不会再有中断，手指会一直按着，
// 所以要主动补读。一直读不到可靠的快照就不知道手指还在不在，应当取消所有触点（touch_cancel，再用 0 个触点调用 touch_encode）。
// 手指按着不动时没有新的数据是正常的，隔一会儿核对一次，不按时间清除
enum { TOUCH_LOST_AFTER = 100, TOUCH_CHECK_EVERY = 1000 };   // 毫秒
struct touch_recovery {
  uint64_t good, failed;                          // 最后一次读到可靠快照、第一次失败的时刻
  bool pending;                                   // 上一次没有读到，要补读
};
// 现在要不要读一次。interrupted：芯片发过中断；down：有手指按着
bool touch_should_read(const struct touch_recovery *r, bool interrupted, bool down, uint64_t now);
// 读完以后调用。返回 true 表示应当取消所有触点，之后等下一次中断
bool touch_after_read(struct touch_recovery *r, bool good, uint64_t now);

// 从屏幕边缘开始的触点，第 i 位对应编号为 i + 1 的触点。抬起的那一帧仍然包含它
unsigned touch_edges(const struct touch_tracker *tracker);

// 识别双击：两次都在 300 毫秒内抬起、没有移动，间隔不超过 400 毫秒，位置相近。每次触点变化时调用，第二次抬起时返回 true。now 的单位是毫秒
struct double_tap {
  uint64_t began, ended;
  uint16_t x, y;
  bool down, moved, once, second;   // once：已有一次单击；second：正在按的是第二次
};
bool touch_double_tap(struct double_tap *t, const struct nvt_contact *contacts, int count, uint64_t now);

// 按键有几个来源，各自记着自己按住的键，合起来才是交给系统的状态。这样双击唤醒松开主屏幕键时，不会把正按着的实体按键也松开
enum button_source { BUTTONS_KEYS, BUTTONS_DOUBLE_TAP, BUTTONS_SCRIPT, BUTTON_SOURCES };
struct button_mixer { uint8_t held[BUTTON_SOURCES], reported, failures; };
uint8_t buttons_held(const struct button_mixer *m);
// 与上次交付的不同时返回 true，*report 是要发送的内容。系统收下以后调用 buttons_delivered。没有收下时调用 buttons_refused，
// 它返回多少毫秒以后再试：按键不再变化时没有别的机会，丢掉的如果是松开，系统会以为一直按着
bool buttons_report(const struct button_mixer *m, uint8_t *report);
void buttons_delivered(struct button_mixer *m, uint8_t report);
unsigned buttons_refused(struct button_mixer *m);

#ifdef __cplusplus
}
#endif
