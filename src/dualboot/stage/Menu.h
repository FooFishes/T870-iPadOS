// 菜单的规则：按键怎样移动、什么时候倒计时、什么时候算选定。不访问硬件，在 tests/ 里有电脑上的测试。
// SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { BUTTON_UP = 1, BUTTON_DOWN = 2, BUTTON_POWER = 4 };
// 有人动过按键以后不再短时间倒计时；但也不能永远停着，屏幕会一直亮
#define MENU_IDLE_MS 60000u
// 去抖用的两次读数最多相隔这么久，平时每 20 毫秒读一次。相隔更久时中间发生了什么不知道，不能合成一次按键
#define MENU_GAP_MS 100u

struct menu {
  uint8_t count, standard;  // 项数；默认项，倒计时结束时启动它
  uint8_t selected;         // 当前高亮
  uint8_t sample, stable;   // 去抖：连续两次相同才算数
  bool sampled;             // sample 有内容
  uint32_t when;            // 读到 sample 的时刻
  bool primed;              // 已经取得第一次读数
  bool touched;             // 有人按过键
  uint32_t deadline;        // 倒计时结束的时刻
};

enum menu_result { MENU_WAIT = 0, MENU_TIMEOUT, MENU_CONFIRMED };

void menu_start(struct menu *m, uint8_t count, uint8_t standard, uint32_t now, uint32_t timeout);
// pressed 是当前按下的键（BUTTON_*），now 是毫秒。只能传真正读到的值：读不到不等于松开
enum menu_result menu_step(struct menu *m, uint8_t pressed, uint32_t now);
// 这一次没有读到按键：按键的状态不变，只看倒计时
enum menu_result menu_tick(struct menu *m, uint32_t now);
// 剩余的秒数，向上取整
uint32_t menu_seconds(const struct menu *m, uint32_t now);
