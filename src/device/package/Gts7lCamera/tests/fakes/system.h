// 插件在电脑上运行时用的系统：对象、画面缓冲区、通知和 Objective-C 的很小一部分，见 system.c。内核一侧是真的 CameraService.cpp，见 plugin-kernel.cpp
#pragma once
#include "../../plugin/Apple.h"

extern Boolean pool_fails;                        // 照片和视频的缓冲区都拿不到
void notices_hold(bool hold);                     // 先不发出通知，模仿系统忙的时候
unsigned notices(const char *name);               // 收到过几次，名字按结尾比较

CMSampleBufferRef sample(double at, double duration, long samples, const char *action, double trim);      // action 不为空：没有内容，只带动作
struct method { const char *class_name, *name; void *code; } extern methods[7];      // 可以替换的方法
struct node_input { uint32_t type; } ;            // 「mediaType」的答案

extern double session_behind;                     // 会话的时钟比系统的慢多少秒

// 由 plugin-kernel.cpp 提供
void kernel_publish(void);
void kernel_parts(uint32_t parts);
void kernel_break(void);                          // 画面的来源放弃了
unsigned logged(const char *text);                // 日志里有几行包含它
bool last_line(const char *text, char *line, size_t size);
void nap(unsigned ms);
int printf(const char *, ...);
