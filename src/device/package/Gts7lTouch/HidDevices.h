// 向系统发布内置的 HID 设备，由 Gts7lTouch 实现。触摸屏和按键之外，手写笔和保护壳（Gts7lPen）也用它
#pragma once
#include <IOKit/IOService.h>

struct gts7l_hid_kind { const char *name; const uint8_t *descriptor; const size_t *descriptorSize; size_t reportSize; };

// 系统驱动 IOHIDEventDriver 的一个对象，它的 dispatchEvent 被换成 mine。mine 处理完要调用 original
struct gts7l_event_hook {
  using Dispatch = void (*)(IOService *driver, void *event, IOOptionBits options);
  Dispatch mine, original;
  uintptr_t table[222];
};

// 创建并启动一个设备，等系统的驱动接管它。properties 可以为空，会写到设备和驱动上。
// hook 不为空时换掉驱动的 dispatchEvent。失败时返回空。不能在中断里调用
extern "C" IOService *gts7l_hid_publish(const gts7l_hid_kind *kind, OSDictionary *properties, gts7l_event_hook *hook);
extern "C" void gts7l_hid_send(IOService *device, const uint8_t *report, size_t length);

// Gts7lPen：笔在屏幕附近。这时手指的触摸当作手掌
extern "C" bool gts7l_pen_near(void);
// Gts7lPen：保护壳已合上。这时双击屏幕不唤醒
extern "C" bool gts7l_cover_closed(void);
