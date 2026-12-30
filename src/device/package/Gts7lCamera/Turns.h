// 谁在使用相机、走到了哪一步。启动和停止都要几十毫秒（上电、写寄存器、等最后一帧），中间会放开锁。
// 这期间不能开始下一次启动，迟到的停止也不能碰到别人的采集，所以每次启动有一个编号，之后的操作都要带上它。
// 内核里的相机服务和插件的每个镜头各用一份。这里只作判断，上锁和睡眠由调用者负责，测试见 tests/turns-test.c
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum turn_phase { TURN_FREE, TURN_STARTING, TURN_RUNNING, TURN_STOPPING };
struct turns {
  uint8_t phase;                  // enum turn_phase
  uint32_t number;                // 最近一次启动的编号，从 1 开始
  const void *owner;
};

// GO：轮到调用者，做完之后要调用 turn_started 或 turn_stopped；WAIT：别人正在启动或停止，等状态改变后再问；
// NO：启动时表示别人正在用，停止时表示没有属于调用者的采集，都不用做事
enum turn_answer { TURN_GO, TURN_WAIT, TURN_NO };
enum turn_answer turn_start(struct turns *t, const void *owner);
void turn_started(struct turns *t, bool ok);
enum turn_answer turn_stop(struct turns *t, const void *owner, uint32_t number);     // number 为 0：不管是哪一次，只要属于 owner
void turn_stopped(struct turns *t);
// 编号为 number 的采集正在运行，并且属于 owner
bool turn_running(const struct turns *t, const void *owner, uint32_t number);

// 借给插件看的那个缓冲区。停止只让硬件停下，插件可能还在读最后一张，所以停止不收回它：插件看完归还，或者它的连接关闭，才能改写。
// 没有还回来之前不能开始下一次采集，否则清空缓冲区和新的画面会写进正在读的那一张
struct lease { const void *owner; uint32_t number; int buffer; };                      // number 为 0：没有借出
void lease_give(struct lease *l, const void *owner, uint32_t number, int buffer);
bool lease_return(struct lease *l, const void *owner, uint32_t number);                 // number 为 0：owner 不在了，不管是哪一次的。返回是否收回了
#ifdef __cplusplus
}
#endif
