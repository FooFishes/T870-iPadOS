// 采集和录像里与时间有关的判断。不调用系统函数，可以在电脑上测试（tests/flow-test.c）。时间都是纳秒
#pragma once
#include <stdbool.h>
#include <stdint.h>

// ---- 照片：每次请求最后要么得到一张照片，要么得到一次明确的失败 ----
// 输出没有准备好、没有空的缓冲区时，用后面的画面再试。期限从按下快门算起，排在后面的不会因为前面的慢而等得更久
enum { PHOTO_PATIENCE_MS = 2000, PHOTO_QUEUE = 8 };
struct photo { uint64_t deadline; uint32_t number, round; };
struct photos { struct photo queue[PHOTO_QUEUE]; uint32_t waiting, number, round; bool open, busy; };
void photos_open(struct photos *p);
void photos_close(struct photos *p);                                     // 采集结束。还在排队的都由 photo_expired 逐个给出
bool photo_wanted(struct photos *p, uint64_t now, uint32_t *number);     // number 只用于日志。返回假：没有在采集或者排满了，调用者马上报告失败
bool photo_expired(struct photos *p, uint32_t *number, uint64_t now);    // 反复调用直到返回假，每次给出一个等不到照片的请求
// 取出等得最久的一个。转换画面、交出视频都要时间，所以在取的时候再看一次期限：过了的也取出来，但不能交付，由调用者报告失败，然后再取。
// 交付时要放开锁，这期间采集可能停止、又重新开始。取出来的请求只由取的人了结：得到 PHOTO_TAKEN 之后必须调用 photo_tried
enum photo_next { PHOTO_NONE, PHOTO_TAKEN, PHOTO_LATE };                 // 没有请求在等；可以交付；已经过期
enum photo_next photo_take(struct photos *p, struct photo *taken, uint64_t now);
enum photo_step { PHOTO_AGAIN, PHOTO_DONE, PHOTO_FAILED };
enum photo_step photo_tried(struct photos *p, const struct photo *taken, uint64_t now, bool delivered);

// ---- 断流：按离上一个完整画面多久判断，不按出错的次数，因为每次等待可能立刻返回，也可能等满一秒 ----
enum feed { FEED_FRAME, FEED_NOTHING, FEED_BROKEN };                     // 有画面；暂时没有；不会再有了
bool feed_over(uint64_t *last, uint64_t now, enum feed what);

// ---- 帧率。单位都是每千秒多少帧，因为有 29.97 这样的 ----
// 从 30 帧里挑 24 帧，间隔总是长短不一，所以让传感器按要的帧率拍。它最低 15 帧，再低时按整数倍拍，每隔几张用一张
enum { RATE_MOST = 30000, RATE_LEAST = 15000 };
uint32_t source_rate(uint32_t rate);                                     // 传感器应该用的帧率
struct pace { uint64_t last; };
bool pace_take(struct pace *p, uint64_t at, uint32_t rate);              // 这一张要不要用。从上一张用了的算起，两边的时钟略有出入也不会越差越多

// ---- 实际的帧率 ----
struct meter { uint64_t last, period; uint32_t sequence; };              // period：平滑后的一帧的时间，0 表示还不知道
void meter_add(struct meter *m, uint64_t at, uint32_t sequence);

// ---- 从内核收到的画面缺了多少 ----
// 只有编号跳过的才是确定缺了的：内核收到了，插件没有来得及读。编号连续时只能看时间，对照传感器的帧期 least 到 most（见 CameraAbi.h）。
// 时间是内核发现一帧写完的时刻推算的，可能晚到。所以间隔变长时先看后面几张：很快又短回来，只是到得不均匀；一直没有短回来，才像是接收端少收了，
// 但没有硬件的帧号可以证明。帧期正在改变时，也可能是新的帧期已经生效，这部分算在 unclear 里
struct lateness { int32_t now, most; };                                  // 比按帧期排的时刻晚多少，单位是千分之一帧（1024 份）
struct supply {
  uint64_t last; uint32_t sequence, least, most;
  uint32_t first, unread;                                                // 读到第一张之前内核已经收到的；之后跳过的。两样之和就是内核记的 dropped
  uint32_t absent, unclear, uneven;                                      // 只看时间：像是没有收到的；分不清的；晚到、之后又补回来的次数
  struct lateness by_least, by_most;                                     // 分别按最短和最长的帧期算
  uint32_t watching;                                                     // 间隔变长之后，还要再看几张
};
void supply_add(struct supply *s, uint64_t at, uint32_t sequence, uint32_t least, uint32_t most);
void supply_end(struct supply *s);                                       // 采集结束。最后几张变长的间隔已经没有画面可以对照，算分不清

// ---- 送去编码的画面：缺了，还是帧率本来就低 ----
// 编码器只知道时间，所以这里没有一项是确定的。一个间隔突然变长时，先看下一个：短了同样多，只是到得不均匀；恢复原样就像是中间缺了画面；
// 也这么长，多半是帧率变低了。突然变短时也先看下一个，帧率变高时会连着短。
// 但如果正好是原来的整数倍，也可能是每隔一张就缺一张，只看时间分不清。所以在恢复原来的间隔之前，按缺了算会是几张，都记在 unclear 里
struct rhythm { int64_t last, step, doubt, brief, base; uint32_t missing, unclear, uneven; bool begun; };       // doubt、brief：刚才的一个长间隔、短间隔；base：变长之前的间隔，0 表示没有疑问
void rhythm_add(struct rhythm *r, int64_t at);
uint32_t rhythm_tail(const struct rhythm *r);                            // 最后一个间隔变长，没有下一个可以对照：如果是缺画面，缺了几张
