// 请求队列，以及控制器和内核共用的内存归谁使用。纯 C，访问硬件的函数由使用者提供，在电脑上用模拟的控制器测试。
//
// 控制器自己会读写两块内存：命令页和数据缓冲。请求交出去以后、确认完成以前，它们归控制器，内核一个字节也不能改。
// 等不到结果时，没有办法知道控制器是不是还会接着写（停下它要复位链路，本驱动不做），所以这两块内存从此作废，
// 直到重启都不再使用，也不释放。
//
// 只用两个槽：
//   0 号  平时的读写。一次一条，使用前先 ufs_port_begin
//   1 号  重启前的最后记录。有自己的命令页、数据缓冲和可写范围，panic 时别的核心可能正停在 0 号槽的半路上，两者互不影响
#ifndef GTS7L_UFS_PORT_H
#define GTS7L_UFS_PORT_H
#include "UfsCore.h"

#ifdef __cplusplus
extern "C" {
#endif

enum ufs_port_state {
  UFS_PORT_OFF = 0,
  UFS_PORT_IDLE,     // 没有人使用
  UFS_PORT_HELD,     // 有一个使用者，只有它能填写内存、发出请求
  UFS_PORT_LOST,     // 有一条请求没有等到结果，内存作废
  UFS_PORT_CLOSED,   // 正常收尾，不再接受请求
};

struct ufs_slot {
  uint8_t *page;             // 命令页。0 号槽的同时也是请求列表所在的页
  uint64_t page_pa, data_pa;
  struct ufs_window window;  // 这个槽唯一可以写入的范围
  uint32_t state;            // enum ufs_port_state
  uint8_t index;
};

struct ufs_port_ops {
  uint32_t (*read)(void *context, uint32_t offset);
  void (*write)(void *context, uint32_t offset, uint32_t value);  // 前后都要有内存屏障
  uint64_t (*now)(void *context);                                 // 微秒
  void (*wait)(void *context, uint32_t microseconds);
};

struct ufs_port {
  const struct ufs_port_ops *ops;
  void *context;
  struct ufs_slot normal, record;
  uint32_t accepted;         // 已经接受、还没有完成的请求
  uint32_t closing;          // 不再接受新的请求
  uint32_t sealed;           // 1 号槽只留给最后的记录，之前得到的许可作废
  bool     last;             // 1 号槽现在的持有者写的是不是最后的记录
  uint64_t deadline;         // 收尾时，正在等待的请求最迟等到这一刻（至少 1 秒），之后也不再发出新的命令。0 表示没有
  // 请求没有等到结果时，停下队列之前的寄存器
  struct { uint32_t doorbell, interrupts, status, errors[5]; } fault;
  // 只由持有 0 号槽的线程更新
  struct { uint64_t commands, retries, busy_us; uint32_t slowest_us; } count;
};

// 使用者填好 ops、context 和 normal 的地址之后调用：清空命令页，把请求列表交给控制器。成功后归调用者持有
bool ufs_port_open(struct ufs_port *p);

// 接受一个请求。返回 false 时什么都没有动过，应当直接报错。成功后不论结果如何都要 finish 一次
bool ufs_port_accept(struct ufs_port *p);
void ufs_port_finish(struct ufs_port *p);

// 取得和归还 0 号槽。没有取得就不能碰它的内存
bool ufs_port_begin(struct ufs_port *p);
void ufs_port_end(struct ufs_port *p);
bool ufs_port_usable(const struct ufs_port *p);
bool ufs_port_lost(const struct ufs_port *p);

// 发出一条命令并等到结果。设备忙、上电通知和被设备中止的命令会重发。
// 返回 UFS_PENDING 表示没有等到结果，这个槽从此作废。返回 UFS_NOT_SENT 表示收尾的期限已过，什么都没有发出
enum ufs_status ufs_port_send(struct ufs_port *p, const struct ufs_command *c, uint8_t lun, uint32_t timeout_us, struct ufs_result *r);
enum ufs_status ufs_port_nop(struct ufs_port *p, uint32_t timeout_us, struct ufs_result *r);

// 收尾：先停止接受，等 ufs_port_drained，再由持有者 close
void ufs_port_stop_accepting(struct ufs_port *p, uint64_t deadline);
bool ufs_port_closing(const struct ufs_port *p);
bool ufs_port_drained(const struct ufs_port *p);
void ufs_port_close(struct ufs_port *p);

// 1 号槽。open 在 record 的地址填好之后调用。begin 不等待，取不到时返回 false。
// last 表示要写最后的记录：从这时起别的写入不能再开始，begin 和每次发出命令之前都会检查。已经发出的那一条要等它结束，
// 这段时间 begin 一直返回 false，请调用者稍后再来。这样旧的写入不会落在最后的记录后面
bool ufs_record_open(struct ufs_port *p);
bool ufs_record_begin(struct ufs_port *p, bool last);
void ufs_record_end(struct ufs_port *p);
enum ufs_status ufs_record_send(struct ufs_port *p, const struct ufs_command *c, uint64_t offset, uint32_t timeout_us, struct ufs_result *r);

#ifdef __cplusplus
}
#endif
#endif
