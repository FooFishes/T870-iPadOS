// GLINK：和协处理器之间按名字区分的多个通道，数据经公共内存里的两个环形缓冲区传送。
// 接收方先登记能收多长的消息（intent），发送方每发一条用掉一个。命令格式见 Linux 的 drivers/rpmsg/qcom_glink_native.c。
// 这里的函数都不等待；调用者保证同一时刻只有一个线程在用。在 tests/ 里有电脑上的测试
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { GLINK_CHANNELS = 24, GLINK_NAME = 32, GLINK_THEIR_INTENTS = 128, GLINK_OUR_INTENTS = 64, GLINK_QUEUE = 128, GLINK_COMMAND = 64 };

struct glink_pipe {
  volatile uint32_t *words, *head, *tail;   // 数据、写到的位置、读到的位置
  uint32_t bytes;
};
struct glink_need { uint32_t size, count; };   // 打开通道时登记几个多长的接收缓冲区
struct glink_events {
  void *context;
  void (*kick)(void *context);                                                     // 敲对方的中断
  void *(*allocate)(void *context, size_t bytes);
  void (*offered)(void *context, const char *name);                                // 对方打开了一个通道
  void (*receive)(void *context, int channel, const uint8_t *data, size_t size);   // 收到一条完整的消息
};
struct glink_ours { uint8_t *data; uint32_t size, have; };
struct glink_theirs { uint32_t id, size; };
struct glink_channel {
  char name[GLINK_NAME];
  uint16_t theirId;                           // 对方给它的编号，我们的编号是下标加 1
  uint8_t used, offered, wanted, opened, accepted, answered, advertised, asked, refused;
  struct glink_need need[4];
  uint32_t oursCount, theirsCount, sent, received, returned;   // returned：对方处理完的消息数
  struct glink_ours ours[GLINK_OUR_INTENTS];
  struct glink_theirs theirs[GLINK_THEIR_INTENTS];
};
struct glink {
  struct glink_pipe in, out;
  struct glink_events events;
  uint32_t features, connected;               // connected：对方已经应答版本
  uint32_t askedToTell;                       // 对方的缓冲区满了，要在读完之后敲它的中断
  uint32_t broken;                            // 不为 0 表示内容不合规则，之后不再处理
  uint32_t dropped, last;                     // 丢弃的命令数和最后一个，供日志使用
  uint32_t commandsIn, commandsOut;           // 收到和发出的命令总数，供日志使用
  uint32_t queueFirst, queueCount;
  struct { uint32_t bytes; uint8_t data[GLINK_COMMAND]; } queue[GLINK_QUEUE];   // 缓冲区满时暂存的命令
  struct glink_channel channels[GLINK_CHANNELS];
};
enum { GLINK_BAD_POSITION = 1, GLINK_BAD_LENGTH = 2, GLINK_QUEUE_FULL = 3, GLINK_NO_MEMORY = 4 };

void glink_begin(struct glink *g);            // in、out、events 填好、其余为零之后调用
unsigned glink_poll(struct glink *g);         // 处理收到的命令，返回条数
// 返回通道编号，失败返回 -1。need 最多 4 组
int glink_open(struct glink *g, const char *name, const struct glink_need *need, unsigned groups);
int glink_ready(const struct glink *g, int channel);
int glink_room(struct glink *g, int channel, uint32_t size);     // 现在就能发出一条这么长的消息。只看，不发送

// 发送一条消息。返回 1 表示发完，0 表示对方暂时收不下，过一会儿用同一个 s 再调用，-1 表示不能发送
struct glink_send { const uint8_t *data; uint32_t size, sent, intent, started; };
int glink_send_some(struct glink *g, int channel, struct glink_send *s);

#ifdef __cplusplus
}
#endif
