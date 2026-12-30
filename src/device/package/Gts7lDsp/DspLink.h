// 和一颗协处理器的连接：状态位、GLINK 通道、消息网络。
//
// 收到的消息分两步处理：
//   runLink 线程持有锁，更新协议的状态，把要交出去的内容复制一份，排进一条队（MessageQueue.h）。它从不等主人
//   每条队有自己的线程，不持有任何锁，把消息交给主人。主人慢只耽误自己那条队
// 队有这几条：control 是回答和网络的控制消息，主人很快就处理完；events 是传感器的读数，会进入 HID，可能很慢；
// 别的驱动用 dsp_open 打开的通道各有一条。
//
// 取锁的顺序：lock、networkLock、一条队的 lock。发送要等对方收下，可能很久，所以持有 networkLock 时不发送，
// 由收到的消息引起的发送先排在 outgoing 里，由 runSender 发出去。主人的函数里可以发送，也可以取自己的锁。
//
// Link、通道、端口和队建立以后一直都在，从不释放，所以锁外用它们的指针是安全的；处理器停了，线程只是没有事做。
// 一条消息从排队到交完只属于一个线程，由它释放
#pragma once
#include <kern/thread.h>
#include "DspHardware.h"
#include "Glink.h"
#include "MessageQueue.h"
#include "Qrtr.h"
#include "RemoteProcessor.h"

namespace dsp { struct Link; struct Lane; }
struct DspChannel {
  dsp::Link *link;
  int number;
  DspReceive receive;                 // 空的表示这是消息网络的通道
  void *context;
  dsp::Lane *lane;                    // 收到的消息排在哪条队里
  IOLock *sending;                    // 一条消息可能分几次写，中间不能插入同一通道的另一条
  bool broken;
  uint32_t unsent;                    // 连着几条没有发出去，由 sending 保护
};

namespace dsp {
struct Delivery { uint64_t arrived; uint32_t missed; };   // 到达的时间（mach_absolute_time）；同一来源在它之前丢了几条
// 一条队和交出它的线程
struct Lane {
  const char *name;
  IOLock *lock;                       // 保护下面几个，只在排进和取出时短暂持有
  struct message_queue queue;
  uint64_t busy, slowest;             // 正在交的这一条什么时候开始的，0 表示没有；最久的一次用了多久
  uint32_t unstored;                  // 没有内存、没能排进来的。小块内存的申请在内核里会一直等，正常不会发生
  int awake;
  using Deliver = void (*)(void *to, uint8_t *content, size_t bytes, const Delivery &d);
  bool start(const char *title);
  // 内容分两段，后一段可以为空。调用者可能持有锁，所以这里只复制
  void put(enum message_kind kind, unsigned source, Deliver deliver, void *to, const void *head, size_t headBytes, const void *data, size_t bytes);
private:
  static void run(void *self, wait_result_t);
};
// 一颗处理器的各条队合起来的情况，时间的单位是毫秒
struct Traffic { uint32_t bytes, count, most, lost, merged, oldest, waited, slowest; const char *where; };

struct Link {
  const Facts *facts;
  volatile uint32_t *stateOut, *stateIn;
  uint32_t stateSeen;                 // 协处理器的状态位，变化时写日志
  bool powerReleased, failed;
  bool verbose;                       // 就绪以后也写详细的状态，供测试
  struct glink *glink;
  IOLock *lock;                       // 保护 glink
  DspChannel channels[GLINK_CHANNELS];
  enum { control, events, firstOwn, laneCount = 4 };
  Lane lanes[laneCount];
  bool taken[laneCount];              // firstOwn 以后的哪几条已经给了某个通道
  uint64_t began;                     // 连接的时间
  uint32_t pending;                   // 中断里收到的信号
  uint32_t interrupts;                // 收到的中断数，供日志使用
  int linkAwake;

  // 在持有锁时看一条消息属于哪一种，只能看内容，不能等待，也不能发送
  using Sort = enum message_kind (*)(void *context, const struct qrtr_packet *packet, uint64_t arrived);
  using Receive = void (*)(void *context, const struct qrtr_packet *packet, const Delivery &d);
  struct qrtr network;
  IOLock *networkLock;                // 保护 network、ports 和 outgoing
  DspChannel *networkChannel;
  struct Port { uint32_t number; Sort sort; Receive receive; void *context; } ports[MESSAGE_SOURCES];
  struct message_queue outgoing;      // 收到的消息引起的发送：问候、确认、回答
  int sendAwake;
  bool introduced;                    // 第一条已经发出。它总是问候，对方收到以后才接受别的

  bool openStates();                  // 建立我们的状态位，启动处理器之前调用
  bool waitReady(unsigned milliseconds);
  bool running(uint32_t *state);      // 是否已经在运行
  void logCrash();
  void logItems();
  void logStates(const char *whose, const volatile uint32_t *block);
  bool openGlink();
  // own：收到的消息单独排一条队，主人的函数可能慢的时候用。receive 为空时是消息网络
  DspChannel *open(const char *name, const struct glink_need *need, unsigned groups, DspReceive receive, void *context, bool own = false);
  bool openNetwork();
  uint32_t processState;              // 它里面主要进程的状态，见 ProcessState.h
  void (*processLost)();              // 那个进程就绪以后又停了。在 control 队里调用，不能等待，可以是 nullptr
  unsigned waitProcess(unsigned milliseconds);   // 等到那个进程就绪或者时间到，返回等了多久
  // 在消息网络里使用一个端口。sort 为空时都是控制消息。控制消息在 control 队的线程里交给 receive，它不能等待；
  // 其余的在 events 队的线程里交，两个线程可能同时在用 context
  bool listen(uint32_t port, Sort sort, Receive receive, void *context);
  bool findService(uint32_t service, struct qrtr_service *found);
  bool canSend(size_t bytes);         // sendTo 现在能马上发出这么长的内容。只看，不发送
  bool sendTo(const struct qrtr_service &service, uint32_t port, const uint8_t *data, size_t bytes);

  void interrupted(unsigned signal);
  void logMessage(const char *what, int channel, const uint8_t *data, size_t size);
private:
  void checkState();
  Traffic traffic();
  void logTraffic(const Traffic &t);
  void logChannels();
  void report();
  uint64_t lookNext, reportNext, reportPause;      // report() 的进度，只在 runLink 里使用
  uint32_t reports, shownCommands, shownSlowest, shownLost;
  bool crowded();
  static void received(void *self, int channel, const uint8_t *data, size_t size);
  bool reply(const struct qrtr_packet *packet, uint32_t fromPort, const uint8_t *data, size_t bytes);
  void watchProcess();
  static void processMessage(void *self, const struct qrtr_packet *packet, const Delivery &d);
  static void locate(void *self, const struct qrtr_packet *packet, const Delivery &d);
  static void runWatch(void *self, wait_result_t);
  static void runSender(void *self, wait_result_t);
  static void runLink(void *self, wait_result_t);
};

void pauseThread(int *awake, unsigned milliseconds);   // 睡到被叫醒或者时间到
void wakeThread(int *awake);                           // 中断里也能用
bool startThread(thread_continue_t body, void *context);
}  // namespace dsp
