// 见 Menu.h
// SPDX-License-Identifier: MIT
#include "Menu.h"

// 时刻是 32 位毫秒数，会回绕，所以比较差值
static bool passed(uint32_t now, uint32_t deadline) { return (int32_t)(now - deadline) >= 0; }

void menu_start(struct menu *m, uint8_t count, uint8_t standard, uint32_t now, uint32_t timeout) {
  m->count = count;
  m->standard = m->selected = standard;
  m->sample = m->stable = 0;
  m->primed = m->touched = m->sampled = false;
  m->deadline = now + timeout;
}

static void touch(struct menu *m, uint32_t now) {
  m->touched = true;
  m->deadline = now + MENU_IDLE_MS;
}

enum menu_result menu_tick(struct menu *m, uint32_t now) {
  if (!passed(now, m->deadline)) return MENU_WAIT;
  m->selected = m->standard;   // 没有按电源键确认，仍然启动默认项
  return MENU_TIMEOUT;
}

enum menu_result menu_step(struct menu *m, uint8_t pressed, uint32_t now) {
  const bool settled = m->sampled && pressed == m->sample && now - m->when <= MENU_GAP_MS;
  m->sample = pressed;
  m->sampled = true;
  m->when = now;
  if (settled && !m->primed) {
    // 开机时就按着的键不算选择：电源键多半还没有松开。按着音量键表示想停在菜单
    m->primed = true;
    m->stable = pressed;
    if (pressed & (BUTTON_UP | BUTTON_DOWN)) touch(m, now);
  } else if (settled && pressed != m->stable) {
    const uint8_t down = pressed & (uint8_t)~m->stable;
    m->stable = pressed;
    if (down & BUTTON_POWER) return MENU_CONFIRMED;
    if (down) touch(m, now);
    if (down & BUTTON_DOWN) m->selected = (uint8_t)((m->selected + 1) % m->count);
    if (down & BUTTON_UP) m->selected = (uint8_t)((m->selected + m->count - 1) % m->count);
  }
  return menu_tick(m, now);
}

uint32_t menu_seconds(const struct menu *m, uint32_t now) {
  return passed(now, m->deadline) ? 0 : (m->deadline - now + 999) / 1000;
}
