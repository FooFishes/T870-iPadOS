// 和一颗协处理器的连接：状态位、GLINK 通道、消息网络。两个线程：一个处理收到的命令，一个把消息交给通道的主人，
// 所以主人的函数可以等待和发送
#pragma once
#include <kern/thread.h>
#include "DspHardware.h"
#include "Glink.h"
#include "Qrtr.h"
#include "RemoteProcessor.h"

namespace dsp { struct Link; }
struct DspChannel {
  dsp::Link *link;
  int number;
  DspReceive receive;
  void *context;
  IOLock *sending;                    // 一条消息可能分几次写，中间不能插入同一通道的另一条
  bool broken;
};

namespace dsp {
struct Link {
  const Facts *facts;
  volatile uint32_t *stateOut, *stateIn;
  uint32_t stateSeen;                 // 协处理器的状态位，变化时写日志
  bool powerReleased, failed;
  bool verbose;                       // 就绪以后也写详细的状态，供测试
  struct glink *glink;
  IOLock *lock;                       // 保护 glink 和 queue
  DspChannel channels[GLINK_CHANNELS];
  struct Message { Message *next; int channel; uint32_t size; } *first, *last;
  uint32_t pending;                   // 中断里收到的信号
  uint32_t interrupts;                // 收到的中断数，供日志使用
  int linkAwake, queueAwake;

  struct qrtr network;
  IOLock *networkLock;
  DspChannel *networkChannel;
  int watchAwake;
  struct Port { uint32_t number; void (*receive)(void *context, const struct qrtr_packet *packet); void *context; } ports[8];

  bool openStates();                  // 建立我们的状态位，启动处理器之前调用
  bool waitReady(unsigned milliseconds);
  bool running(uint32_t *state);      // 是否已经在运行
  void logCrash();
  void logItems();
  void logStates(const char *whose, const volatile uint32_t *block);
  bool openGlink();
  DspChannel *open(const char *name, const struct glink_need *need, unsigned groups, DspReceive receive, void *context);
  bool openNetwork();
  uint32_t processState;              // 它里面主要进程的状态，见 ProcessState.h
  void (*processLost)();              // 那个进程就绪以后又停了。在消息线程里调用，不能等待，可以是 nullptr
  unsigned waitProcess(unsigned milliseconds);   // 等到那个进程就绪或者时间到，返回等了多久
  // 在消息网络里使用一个端口。receive 在驱动的线程里运行，不能等待
  bool listen(uint32_t port, void (*receive)(void *context, const struct qrtr_packet *packet), void *context);
  bool findService(uint32_t service, struct qrtr_service *found);
  bool sendTo(const struct qrtr_service &service, uint32_t port, const uint8_t *data, size_t bytes);

  void interrupted(unsigned signal);
  void logMessage(const char *what, int channel, const uint8_t *data, size_t size);
private:
  void checkState();
  void logTraffic();
  void watchProcess();
  static void runWatch(void *self, wait_result_t);
  static void processMessage(void *self, const struct qrtr_packet *packet);
  static void locate(void *self, const struct qrtr_packet *packet);
  static void runLink(void *self, wait_result_t);
  static void runQueue(void *self, wait_result_t);
};

void pauseThread(int *awake, unsigned milliseconds);   // 睡到被叫醒或者时间到
void wakeThread(int *awake);                           // 中断里也能用
bool startThread(thread_continue_t body, void *context);
}  // namespace dsp
