// 收到的消息交给主人之前排的队。主人可能很慢（HID 那边堵住时），队不能无限地长，所以各种消息的处理不同：
//   控制消息     请求的回答、状态变化、归还的缓冲区。排在最前面，从不丢
//   要留下的     按到达的顺序，从不丢
//   连续的样本   按到达的顺序。占的内存超过上限时丢掉最老的，下一条会说明它前面缺了几条
//   只看最新的   光线这一类。排着的还没有交出去时，换成新的
// 这里不加锁、不分配内存，由调用者保证同一时刻只有一个线程在用。在 tests/ 里有电脑上的测试
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum message_kind { MESSAGE_CONTROL, MESSAGE_KEPT, MESSAGE_ORDERED, MESSAGE_LATEST };
enum { MESSAGE_SOURCES = 8, MESSAGE_LIMIT = 64 << 10 };       // 几个来源；样本最多占多少内存，约三百条，三四个传感器一两秒的量

struct message {                    // 放在一条消息的最前面，其余的内容由调用者决定
  struct message *next;
  uint64_t arrived;                 // 到达的时间，单位由调用者决定
  uint32_t bytes;                   // 占多少内存
  uint32_t missed;                  // 取出时填写：同一来源在它之前丢了几条
  uint8_t kind, source;             // source 小于 MESSAGE_SOURCES
};
struct message_chain { struct message *first, *last; };
struct message_queue {              // 开始时全部为 0
  struct message_chain control, others;
  uint32_t count, bytes;            // 正在排队的
  uint32_t loose;                   // 其中样本占的，只有这些可以丢
  uint32_t most, lost, merged;      // 排得最多时的字节数；丢了几条；换成新的有几条
  uint64_t longest;                 // 等得最久的一条等了多久
  uint32_t gaps[MESSAGE_SOURCES];   // 各个来源丢了几条，还没有告诉主人
};
// 排进去。返回因此不要了的消息，由调用者释放
struct message *message_put(struct message_queue *q, struct message *m);
struct message *message_take(struct message_queue *q, uint64_t now);           // 没有时返回 NULL
uint64_t message_oldest(const struct message_queue *q, uint64_t now);          // 最老的一条已经等了多久

#ifdef __cplusplus
}
#endif
