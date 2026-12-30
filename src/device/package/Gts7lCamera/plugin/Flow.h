// 采集和录像里与时间有关的判断。不调用系统函数，可以在电脑上测试（tests/flow-test.c）。时间都是纳秒
#pragma once
#include <stdbool.h>
#include <stdint.h>

// ---- 照片：每次请求最后要么得到一张照片，要么得到一次明确的失败 ----
enum { PHOTO_PATIENCE_MS = 2000 };               // 输出没有准备好、没有空的缓冲区时，用后面的画面再试，最多试这么久
struct photos { uint32_t waiting; uint64_t since; bool open; };
void photos_open(struct photos *p);
bool photo_wanted(struct photos *p, uint64_t now);                       // 返回假：没有在采集，调用者马上报告失败
enum photo_step { PHOTO_AGAIN, PHOTO_DONE, PHOTO_FAILED };
enum photo_step photo_tried(struct photos *p, uint64_t now, bool delivered);     // 有请求在等时，每个画面调用一次；没有画面时也要调用
uint32_t photos_close(struct photos *p);                                 // 采集结束。返回还有几个没有结果，由调用者逐个报告失败

// ---- 断流：按离上一个完整画面多久判断，不按出错的次数，因为每次等待可能立刻返回，也可能等满一秒 ----
enum feed { FEED_FRAME, FEED_NOTHING, FEED_BROKEN };                     // 有画面；暂时没有；不会再有了
bool feed_over(uint64_t *last, uint64_t now, enum feed what);

// ---- 系统限制最高帧率时，按时间挑出要用的画面 ----
struct pace { uint64_t next; };
bool pace_take(struct pace *p, uint64_t at, uint32_t rate);              // rate 不低于传感器的 30 帧时全都要

// ---- 实际的帧率 ----
struct meter { uint64_t last, period; uint32_t sequence; };              // period：平滑后的一帧的时间，0 表示还不知道
void meter_add(struct meter *m, uint64_t at, uint32_t sequence);

// ---- 录像的时间戳：缺了画面，还是帧率本来就低 ----
// 一个间隔突然变长时，先看下一个：也这么长就是帧率变低了，恢复原样才是中间缺了画面
struct rhythm { int64_t last, step, doubt; uint32_t missing; bool begun; };
void rhythm_add(struct rhythm *r, int64_t at);
