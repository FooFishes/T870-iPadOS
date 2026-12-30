/* SPDX-License-Identifier: MIT */
/* 通过 DSI 控制器设置和读取 NT36523 面板的亮度，与硬件访问方式无关，可以在电脑上测试。
   只提供这两个操作：别的面板命令（开关屏、复位、写入面板存储器）在这里没有入口。

   引导程序已经点亮屏幕，控制器一直在以视频模式发送画面。命令先写进控制器自带的缓冲区，不需要内存和 SMMU，
   再由控制器在两帧画面之间的空隙里发出。寄存器编号和流程对照三星公开的内核源码（dsi_ctrl_reg.h、dsi_ctrl_hw_cmn.c）。 */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  DSI_VERSION = 0x000, DSI_CTRL = 0x004, DSI_STATUS = 0x008, DSI_FIFO_STATUS = 0x00c, DSI_VIDEO_CTRL = 0x010, DSI_ACTIVE_H = 0x024,
  DSI_ACTIVE_V = 0x028, DSI_TOTAL = 0x02c, DSI_DMA_CTRL = 0x03c, DSI_DMA_LENGTH = 0x04c, DSI_ACK_ERROR = 0x068, DSI_READ_DATA0 = 0x06c,
  DSI_TRIGGER_CTRL = 0x084, DSI_DMA_TRIGGER = 0x090, DSI_LANE_STATUS = 0x0a8, DSI_PHY_ERROR = 0x0b4, DSI_TIMEOUT = 0x0c0, DSI_EOT_CTRL = 0x0cc,
  DSI_DMA_SCHEDULE = 0x100, DSI_INTERRUPTS = 0x110, DSI_CLOCK_CTRL = 0x11c, DSI_CLOCK_STATUS = 0x120, DSI_PATTERN_CTRL = 0x15c,
  DSI_PATTERN_DATA = 0x17c, DSI_READ_CTRL = 0x1d4, DSI_PATTERN_RESET = 0x1ec, DSI_CPHY_MODE = 0x2d8,
};
enum { PANEL_WIDTH = 800, PANEL_HEIGHT = 2560 };   /* 每个控制器负责屏幕的一半 */

/* 面板的亮度数值就是背光 PWM 的占空比。三星的换算：382 约 500 尼特，是平时的最高值；
   462 约 600 尼特，只在强光下由环境光传感器启用，这里不用。设备树规定的最小值是 4 */
enum { BACKLIGHT_OFF = 0, BACKLIGHT_MIN = 4, BACKLIGHT_DEFAULT = 133, BACKLIGHT_MAX = 382, BACKLIGHT_NITS = 500 };

struct dsi_io {
  void *cookie;
  uint32_t (*read)(void *cookie, uint32_t offset);
  void (*write)(void *cookie, uint32_t offset, uint32_t value);
  void (*delay)(void *cookie, unsigned us);
};

enum dsi_result {
  DSI_OK,
  DSI_WRONG_VERSION,   /* 不是 SM8250 的 2.4 版控制器 */
  DSI_NO_PICTURE,      /* 没有在以视频模式输出画面 */
  DSI_WRONG_SIZE,      /* 画面尺寸不是这块面板的 */
  DSI_BUSY,            /* 缓冲区或命令通道正在使用 */
  DSI_NOT_SENT,        /* 限时内没有发出去 */
  DSI_LINK_ERROR,      /* 发送期间出现了新的错误 */
  DSI_NO_ANSWER,       /* 面板没有回答 */
};

struct dsi_report {
  uint32_t waited;                       /* 等待发送完成的时间，微秒 */
  uint32_t interrupts, fifo, timeout, ack, phy; /* 完成时的状态。后四个只含这次新出现的错误 */
  uint32_t answer;                       /* 面板回答的原始数据 */
};

/* 只读：能不能安全地发送亮度命令 */
enum dsi_result dsi_check(const struct dsi_io *io);
/* 设置亮度。BACKLIGHT_OFF 关掉背光，其他数值会限制在 BACKLIGHT_MIN 和 BACKLIGHT_MAX 之间。控制器的设置在结束后恢复原样，画面不受影响 */
enum dsi_result dsi_set_brightness(const struct dsi_io *io, uint32_t level, struct dsi_report *report);
/* 读取面板当前的亮度 */
enum dsi_result dsi_get_brightness(const struct dsi_io *io, uint32_t *level, struct dsi_report *report);

/* 系统请求的数值换成允许的亮度。熄屏时系统先请求最暗，再提交空白画面，背光在那时才关掉，见 Backlight.cpp */
uint32_t backlight_level(int64_t requested);
/* 系统用尼特表示亮度时用这个，nits 是 16.16 格式。背光的亮度与占空比成正比 */
uint32_t backlight_level_for_nits(int64_t nits);
/* 渐变过程中 elapsed 时刻的亮度，时间单位任意 */
uint32_t backlight_fade(uint32_t from, uint32_t to, uint64_t elapsed, uint64_t total);

#ifdef __cplusplus
}
#endif
