/* SPDX-License-Identifier: MIT */
#include "PanelLink.h"

enum {
  CTRL_ON = 1u << 0, CTRL_VIDEO = 1u << 1, CTRL_COMMAND = 1u << 2,
  STATUS_DMA_BUSY = 1u << 1, STATUS_VIDEO_BUSY = 1u << 3,
  DMA_LOW_POWER = 1u << 26, DMA_EMBEDDED = 1u << 28,          /* 命令头和内容一起放在缓冲区里 */
  DMA_LONG_PACKET = 1u << 24, DMA_COUNT_SELECT = 1u << 29, DMA_MASTER = 1u << 30,
  SCHEDULE_ON = 1u << 28,
  TRIGGER_MASK = 7, TRIGGER_SOFTWARE = 4,
  PATTERN_FROM_BUFFER = 1u << 1 | 1u << 2 | 3u << 16,         /* 命令取自控制器自带的缓冲区 */
  EVENT_SENT = 1u << 0, EVENT_ANSWERED = 1u << 20,
  FRAME_LIMIT = 50, STEP = 1000,                              /* 最多等 50 毫秒，最慢的刷新率（48 Hz）也有两帧 */
};
#define DMA_BROADCAST (1u << 31)
#define EVENT_MASKS 0xa222aa02u                               /* 中断寄存器里的允许位。其余是写 1 清除的状态位 */
#define FIFO_ERRORS (0xccccu << 16 | 1u << 7 | 1u << 10)
/* 命令头：0 到 15 位是长度或参数，16 到 23 位是类型 */
#define PACKET_LAST (1u << 31)
#define PACKET_LONG (1u << 30)
#define PACKET_ANSWER (1u << 29)
enum { TYPE_DCS_LONG_WRITE = 0x39, TYPE_DCS_READ = 0x06, TYPE_ANSWER_SIZE = 0x37, DCS_SET_BRIGHTNESS = 0x51, DCS_GET_BRIGHTNESS = 0x52 };

static uint32_t get(const struct dsi_io *io, uint32_t reg) { return io->read(io->cookie, reg); }
static void put(const struct dsi_io *io, uint32_t reg, uint32_t value) { io->write(io->cookie, reg, value); }

enum dsi_result dsi_check(const struct dsi_io *io) {
  if (get(io, DSI_VERSION) != 0x20040000) return DSI_WRONG_VERSION;
  if ((get(io, DSI_CTRL) & (CTRL_ON | CTRL_VIDEO)) != (CTRL_ON | CTRL_VIDEO) || !(get(io, DSI_STATUS) & STATUS_VIDEO_BUSY)) return DSI_NO_PICTURE;
  uint32_t h = get(io, DSI_ACTIVE_H), v = get(io, DSI_ACTIVE_V);
  if ((h >> 16) - (h & 0xffff) != PANEL_WIDTH || (v >> 16) - (v & 0xffff) != PANEL_HEIGHT) return DSI_WRONG_SIZE;
  if (get(io, DSI_PATTERN_CTRL) || (get(io, DSI_STATUS) & STATUS_DMA_BUSY)) return DSI_BUSY;
  return DSI_OK;
}

static void clear_events(const struct dsi_io *io, uint32_t events) {
  put(io, DSI_INTERRUPTS, (get(io, DSI_INTERRUPTS) & EVENT_MASKS) | events);
}

static int wait_event(const struct dsi_io *io, uint32_t event, uint32_t *waited) {
  for (unsigned i = 0; i < FRAME_LIMIT; i++) {
    if (get(io, DSI_INTERRUPTS) & event) return 1;
    io->delay(io->cookie, STEP);
    *waited += STEP;
  }
  return (get(io, DSI_INTERRUPTS) & event) != 0;
}

static void empty_buffer(const struct dsi_io *io) {
  put(io, DSI_PATTERN_CTRL, 0);
  put(io, DSI_PATTERN_RESET, 1);
  io->delay(io->cookie, 1);
  put(io, DSI_PATTERN_RESET, 0);
}

static enum dsi_result send(const struct dsi_io *io, uint32_t first, uint32_t second, int low_power, struct dsi_report *report) {
  *report = (struct dsi_report){0};
  enum dsi_result result = dsi_check(io);
  if (result != DSI_OK) return result;
  const uint32_t control = get(io, DSI_CTRL), dma = get(io, DSI_DMA_CTRL), schedule = get(io, DSI_DMA_SCHEDULE), trigger = get(io, DSI_TRIGGER_CTRL),
                 length = get(io, DSI_DMA_LENGTH), fifo = get(io, DSI_FIFO_STATUS), timeout = get(io, DSI_TIMEOUT), ack = get(io, DSI_ACK_ERROR),
                 phy = get(io, DSI_PHY_ERROR);
  const uint32_t events = EVENT_SENT | (first & PACKET_ANSWER ? EVENT_ANSWERED : 0);

  empty_buffer(io);
  clear_events(io, events);
  put(io, DSI_CTRL, control | CTRL_COMMAND);
  /* 等最后一行画面发完再发命令。这里的行号从场同步开始数 */
  put(io, DSI_DMA_SCHEDULE, (schedule & ~0xffffu) | SCHEDULE_ON | ((get(io, DSI_ACTIVE_V) >> 16) + 1));
  put(io, DSI_TRIGGER_CTRL, (trigger & ~(uint32_t)TRIGGER_MASK) | TRIGGER_SOFTWARE);
  put(io, DSI_PATTERN_CTRL, PATTERN_FROM_BUFFER);
  put(io, DSI_PATTERN_DATA, first);
  put(io, DSI_PATTERN_DATA, second);                         /* 缓冲区要求字数是偶数 */
  put(io, DSI_DMA_CTRL, (dma & ~(DMA_BROADCAST | DMA_MASTER | DMA_COUNT_SELECT | DMA_LOW_POWER | DMA_LONG_PACKET)) | DMA_EMBEDDED | (low_power ? DMA_LOW_POWER : 0));
  put(io, DSI_DMA_LENGTH, first & PACKET_LONG ? 8 : 4);
  put(io, DSI_DMA_TRIGGER, 1);

  if (!wait_event(io, EVENT_SENT, &report->waited)) result = DSI_NOT_SENT;
  else if (first & PACKET_ANSWER) {
    if (!wait_event(io, EVENT_ANSWERED, &report->waited)) result = DSI_NO_ANSWER;
    report->answer = get(io, DSI_READ_DATA0);
  }
  report->interrupts = get(io, DSI_INTERRUPTS);
  report->fifo = get(io, DSI_FIFO_STATUS) & ~fifo & FIFO_ERRORS;
  report->timeout = get(io, DSI_TIMEOUT) & ~timeout;
  report->ack = get(io, DSI_ACK_ERROR) & ~ack;
  report->phy = get(io, DSI_PHY_ERROR) & ~phy;
  if (result == DSI_OK && (report->fifo || report->timeout || report->ack || report->phy)) result = DSI_LINK_ERROR;

  put(io, DSI_CTRL, control);
  empty_buffer(io);
  put(io, DSI_DMA_CTRL, dma);
  put(io, DSI_DMA_LENGTH, length);
  put(io, DSI_DMA_SCHEDULE, schedule);
  put(io, DSI_TRIGGER_CTRL, trigger);
  clear_events(io, events);
  return result;
}

enum dsi_result dsi_set_brightness(const struct dsi_io *io, uint32_t level, struct dsi_report *report) {
  if (level != BACKLIGHT_OFF) level = backlight_level(level);
  /* 内容是三个字节：命令、高 8 位、低 8 位；最后一个字节只是补齐 */
  return send(io, PACKET_LAST | PACKET_LONG | (uint32_t)TYPE_DCS_LONG_WRITE << 16 | 3, DCS_SET_BRIGHTNESS | (level >> 8) << 8 | (level & 0xff) << 16 | 0xffu << 24, 0, report);
}

enum dsi_result dsi_get_brightness(const struct dsi_io *io, uint32_t *level, struct dsi_report *report) {
  enum dsi_result result = send(io, PACKET_LAST | (uint32_t)TYPE_ANSWER_SIZE << 16 | 2, 0, 1, report);
  if (result != DSI_OK) return result;
  put(io, DSI_READ_CTRL, 1);
  put(io, DSI_READ_CTRL, 0);
  result = send(io, PACKET_LAST | PACKET_ANSWER | (uint32_t)TYPE_DCS_READ << 16 | DCS_GET_BRIGHTNESS, 0, 1, report);
  if (result != DSI_OK) return result;
  /* 最高字节是回答的类型：0x21 带一个字节，0x22 带两个 */
  uint32_t type = report->answer >> 24;
  if (type == 0x22) *level = report->answer >> 8 & 0xffff;
  else if (type == 0x21) *level = report->answer >> 16 & 0xff;
  else return DSI_NO_ANSWER;
  return DSI_OK;
}

uint32_t backlight_level(int64_t requested) {
  return requested < BACKLIGHT_MIN ? BACKLIGHT_MIN : requested > BACKLIGHT_MAX ? BACKLIGHT_MAX : (uint32_t)requested;
}

uint32_t backlight_level_for_nits(int64_t nits) {
  if (nits >= (int64_t)BACKLIGHT_NITS << 16) return BACKLIGHT_MAX;
  return backlight_level(nits <= 0 ? 0 : (nits * BACKLIGHT_MAX / BACKLIGHT_NITS + 0x8000) >> 16);
}

uint32_t backlight_fade(uint32_t from, uint32_t to, uint64_t elapsed, uint64_t total) {
  if (elapsed >= total) return to;
  return from < to ? from + (uint32_t)((to - from) * elapsed / total) : from - (uint32_t)((from - to) * elapsed / total);
}
