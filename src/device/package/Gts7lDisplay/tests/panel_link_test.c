/* 验证 PanelLink.c。编译：gcc -I. tests/panel_link_test.c PanelLink.c
   用一个模拟的控制器和面板：只有设置正确时命令才会发出，面板遇到亮度以外的命令就算失败 */
#include "PanelLink.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok && failures++ < 20) printf("失败：%s\n", what); }

static struct {
  uint32_t reg[0x400 / 4], fifo[8], count;
  uint64_t now, sent_at, answer_at;
  uint32_t frame, blank_at;                  /* 每帧的微秒数，画面结束的时刻 */
  int silent, mute, noisy, pending;          /* 控制器不发送、面板不回答、发送时出错 */
  uint32_t level, answer_size, packets, writes, broken;
} m;

static void receive(void) {
  uint32_t head = m.fifo[0], type = head >> 16 & 0x3f;
  m.packets++;
  check(head >> 31 && m.count == 2, "每次只发一条命令，两个字");
  if (type == 0x39) {
    check((head & 0xffff) == 3 && (head & 1u << 30) && !(head & 1u << 29) && m.reg[DSI_DMA_LENGTH / 4] == 8, "写命令的头");
    check((m.fifo[1] & 0xff) == 0x51, "只允许写亮度");
    m.level = (m.fifo[1] >> 8 & 0xff) << 8 | (m.fifo[1] >> 16 & 0xff);
  } else if (type == 0x37) {
    check(!(head & 3u << 29) && m.reg[DSI_DMA_LENGTH / 4] == 4, "回答长度的头");
    m.answer_size = head & 0xffff;
  } else if (type == 0x06) {
    check((head & 0xffff) == 0x52 && (head & 1u << 29) && !(head & 1u << 30) && m.reg[DSI_DMA_LENGTH / 4] == 4, "只允许读亮度");
    if (!m.mute) m.answer_at = m.now + 200;
  } else check(0, "不认识的命令");
}
static void advance(void) {
  if (m.pending && m.now >= m.sent_at) {
    m.pending = 0;
    receive();
    m.reg[DSI_INTERRUPTS / 4] |= 1;
    if (m.noisy) m.reg[DSI_FIFO_STATUS / 4] |= 1u << 19;
  }
  if (m.answer_at && m.now >= m.answer_at) {
    m.answer_at = 0;
    m.reg[DSI_READ_DATA0 / 4] = m.answer_size == 2 ? 0x22u << 24 | m.level << 8 | 0x5a : 0x21u << 24 | (m.level & 0xff) << 16;
    m.reg[DSI_INTERRUPTS / 4] |= 1u << 20;
  }
}
static uint32_t rd(void *c, uint32_t at) { (void)c; advance(); return m.reg[at / 4]; }
static void wr(void *c, uint32_t at, uint32_t v) {
  (void)c;
  advance();
  m.writes++;
  switch (at) {
    case DSI_INTERRUPTS: {
      const uint32_t masks = 0xa222aa02u;
      m.reg[at / 4] = (m.reg[at / 4] & ~masks & ~v) | (v & masks);
      return;
    }
    case DSI_PATTERN_DATA: check(m.reg[DSI_PATTERN_CTRL / 4] == 0x30006, "先选择缓冲区再写入"); if (m.count < 8) m.fifo[m.count++] = v; return;
    case DSI_PATTERN_RESET: if (v) { m.count = 0; m.pending = 0; } return;
    case DSI_READ_CTRL: if (v) m.reg[DSI_READ_DATA0 / 4] = 0; return;
    case DSI_DMA_TRIGGER: {
      uint32_t dma = m.reg[DSI_DMA_CTRL / 4], line = m.reg[DSI_DMA_SCHEDULE / 4];
      int read = (m.fifo[0] >> 16 & 0x3f) != 0x39;
      check((m.reg[DSI_CTRL / 4] & 7) == 7, "发送时画面和命令都要开着");
      check((dma & 1u << 28) && !(dma & (1u << 31 | 1u << 30 | 1u << 29 | 1u << 24)), "命令通道的设置");
      check(!(dma & 1u << 26) == !read, "写用高速模式，读用低功耗模式");
      check((m.reg[DSI_TRIGGER_CTRL / 4] & 7) == 4, "由软件触发");
      check((line >> 28 & 1) && (line & 0xffff) == (m.reg[DSI_ACTIVE_V / 4] >> 16) + 1, "在画面结束之后发送");
      if (m.silent) return;
      m.pending = 1;
      m.sent_at = m.now - m.now % m.frame + m.blank_at + (m.now % m.frame > m.blank_at ? m.frame : 0);
      return;
    }
    /* 发送期间可以改、之后必须复原的寄存器 */
    case DSI_CTRL: check((v & 3) == 3, "不能停下画面"); break;
    case DSI_PATTERN_CTRL: case DSI_DMA_CTRL: case DSI_DMA_LENGTH: case DSI_DMA_SCHEDULE: case DSI_TRIGGER_CTRL: break;
    default: m.broken++;
  }
  m.reg[at / 4] = v;
}
static void wait_us(void *c, unsigned us) { (void)c; m.now += us; advance(); }
static const struct dsi_io io = {0, rd, wr, wait_us};

static void power_on(void) {
  memset(&m, 0, sizeof m);
  m.frame = 20833; m.blank_at = 10000; m.now = rand() % 100000; m.level = 255;
  m.reg[DSI_VERSION / 4] = 0x20040000;
  m.reg[DSI_CTRL / 4] = 0x010001f3;
  m.reg[DSI_STATUS / 4] = 8;
  m.reg[DSI_ACTIVE_H / 4] = (32 + 800) << 16 | 32;
  m.reg[DSI_ACTIVE_V / 4] = (8 + 2560) << 16 | 8;
  m.reg[DSI_DMA_CTRL / 4] = 1u << 31 | 1u << 30 | 1u << 28 | (rand() & 1u) << 26;
  m.reg[DSI_DMA_SCHEDULE / 4] = rand() & 0xffff;
  m.reg[DSI_DMA_LENGTH / 4] = 0x40;
  m.reg[DSI_TRIGGER_CTRL / 4] = 0x80000000u | (rand() & 7);
  m.reg[DSI_INTERRUPTS / 4] = 0x02000000 | (rand() & 1) | (rand() & 1) << 20;   /* 上次留下的状态 */
  m.reg[DSI_FIFO_STATUS / 4] = 0x11111000;
}
/* 除了状态类寄存器，前后必须完全一样 */
static void same(const uint32_t *before) {
  for (uint32_t at = 0; at < 0x400; at += 4)
    if (at != DSI_INTERRUPTS && at != DSI_READ_DATA0 && at != DSI_FIFO_STATUS) check(m.reg[at / 4] == before[at / 4], "控制器的设置要恢复原样");
  check((m.reg[DSI_INTERRUPTS / 4] & 0xa222aa02u) == (before[DSI_INTERRUPTS / 4] & 0xa222aa02u), "不能改动中断的允许位");
  check(!m.broken && !m.pending && !m.count, "没有留下未完成的命令");
}

int main(void) {
  struct dsi_report r;
  uint32_t before[0x100], level;
  srand(870);
  for (uint32_t want = 0; want < 600; want++) {
    power_on(); memcpy(before, m.reg, sizeof before);
    check(dsi_set_brightness(&io, want, &r) == DSI_OK, "设置亮度");
    uint32_t expected = want == BACKLIGHT_OFF ? 0 : want < 4 ? 4 : want > 382 ? 382 : want;
    check(m.level == expected && m.packets == 1, "面板收到的亮度");
    check(r.waited <= 25000 && !r.fifo && !r.timeout && !r.ack && !r.phy, "一帧之内发完");
    same(before);
    check(dsi_get_brightness(&io, &level, &r) == DSI_OK && level == expected && m.packets == 3, "读回的亮度");
    same(before);
  }
  /* 不符合条件时，一个寄存器都不能写 */
  static const struct { uint32_t reg, value; enum dsi_result result; } wrong[] = {
    {DSI_VERSION, 0x20030000, DSI_WRONG_VERSION}, {DSI_VERSION, 0, DSI_WRONG_VERSION}, {DSI_CTRL, 0x010001f5, DSI_NO_PICTURE}, {DSI_CTRL, 0, DSI_NO_PICTURE},
    {DSI_STATUS, 0, DSI_NO_PICTURE}, {DSI_ACTIVE_H, (32 + 540) << 16 | 32, DSI_WRONG_SIZE}, {DSI_ACTIVE_V, 0, DSI_WRONG_SIZE}, {DSI_STATUS, 10, DSI_BUSY}, {DSI_PATTERN_CTRL, 1, DSI_BUSY}};
  for (unsigned i = 0; i < sizeof wrong / sizeof *wrong; i++) {
    power_on(); m.reg[wrong[i].reg / 4] = wrong[i].value;
    check(dsi_check(&io) == wrong[i].result && dsi_set_brightness(&io, 100, &r) == wrong[i].result && dsi_get_brightness(&io, &level, &r) == wrong[i].result, "拒绝发送的原因");
    check(!m.writes && m.level == 255, "拒绝时不能写寄存器");
  }
  /* 控制器没有反应：限时放弃，并恢复原样 */
  power_on(); m.silent = 1; memcpy(before, m.reg, sizeof before);
  uint64_t begin = m.now;
  check(dsi_set_brightness(&io, 100, &r) == DSI_NOT_SENT && m.now - begin < 60000, "限时放弃");
  same(before);
  m.silent = 0;
  check(dsi_set_brightness(&io, 100, &r) == DSI_OK && m.level == 100 && m.packets == 1, "之后还能继续使用");
  /* 面板不回答 */
  power_on(); m.mute = 1; memcpy(before, m.reg, sizeof before); begin = m.now; level = 7;
  check(dsi_get_brightness(&io, &level, &r) == DSI_NO_ANSWER && level == 7 && m.now - begin < 200000, "面板不回答");
  same(before);
  /* 发送时出错要报告；以前留下的错误不算 */
  power_on(); m.noisy = 1;
  check(dsi_set_brightness(&io, 100, &r) == DSI_LINK_ERROR && r.fifo == 1u << 19, "报告新的错误");
  power_on(); m.noisy = 1; m.reg[DSI_FIFO_STATUS / 4] |= 1u << 19;
  check(dsi_set_brightness(&io, 100, &r) == DSI_OK, "以前的错误不算");

  check(backlight_level(-5) == 4 && backlight_level(0) == 4 && backlight_level(1ll << 40) == 382 && backlight_level(200) == 200, "亮度的范围");
  check(backlight_level_for_nits(500 << 16) == 382 && backlight_level_for_nits(250 << 16) == 191 && backlight_level_for_nits(1ll << 60) == 382, "尼特换成亮度");
  check(backlight_level_for_nits(0) == 4 && backlight_level_for_nits(-1) == 4 && backlight_level_for_nits(1 << 16) == 4 && backlight_level_for_nits(6 << 16) == 5, "很暗的尼特");
  for (unsigned i = 0; i < 20000; i++) {
    uint32_t a = 4 + rand() % 379, b = 4 + rand() % 379, last = a;
    uint64_t total = 1 + rand() % 5000000;
    for (uint64_t t = 0; t <= total; t += 1 + total / 7) {
      uint32_t now = backlight_fade(a, b, t, total);
      check(a <= b ? now >= last && now <= b : now <= last && now >= b, "渐变只朝一个方向");
      last = now;
    }
    check(backlight_fade(a, b, 0, total) == a && backlight_fade(a, b, total, total) == b && backlight_fade(a, b, 0, 0) == b, "渐变的两端");
  }
  printf("%s：%u 项检查，%u 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
