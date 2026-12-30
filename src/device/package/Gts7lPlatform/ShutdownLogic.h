// 关机期限的判断。纯 C，可以在电脑上测试。
#ifndef GTS7L_SHUTDOWN_LOGIC_H
#define GTS7L_SHUTDOWN_LOGIC_H
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  SHUTDOWN_QUIET_MS = 5000,    // 这么久没有任何进展，就认为停住了
  SHUTDOWN_EXTRA_MS = 30000,   // 过了期限但仍有进展时，最多再等这么久
  SHUTDOWN_IDLE_MS = 1000,     // 最后一次同步之后，这么久没有新的命令，也没有等待的请求，才算写完
  SHUTDOWN_SETTLE_MS = 30000,  // 一轮最多等这么久
  SHUTDOWN_ROUNDS = 5,         // 不急着断电时，最多等几轮
  SHUTDOWN_VOLUMES = 16,       // 最多记住几个卷
};

struct shutdown_watch {
  uint64_t began, moved;       // 开始的时刻，最近一次有进展的时刻，毫秒
  uint64_t mark;               // 上次看到的进展：完成的闪存命令数、关机的阶段等合成的一个数，变了就是有进展
  uint32_t limit;              // 期限，毫秒。0 表示没有期限
};

void shutdown_watch_begin(struct shutdown_watch *w, uint64_t now, uint32_t limit_ms, uint64_t mark);
// 该由计时的一方收尾时返回 true。storage 为 false 表示闪存已经不能用，再等也写不进去
bool shutdown_watch_expired(struct shutdown_watch *w, uint64_t now, uint64_t mark, bool storage);

// 期限到了以后、切断电源之前，等要写的都写完。同步由别的线程做，synced 表示期限之后的那一次已经返回
enum shutdown_settled {
  SHUTDOWN_WAIT,
  SHUTDOWN_IDLE,               // 同步过，之后闪存静下来了
  SHUTDOWN_NOT_SYNCED,         // 等不到同步返回
  SHUTDOWN_STILL_BUSY,         // 一直有请求
  SHUTDOWN_NO_STORAGE,         // 闪存已经不能用
};
struct shutdown_settle { uint64_t began, moved, mark; };
void shutdown_settle_begin(struct shutdown_settle *s, uint64_t now, uint64_t commands);
enum shutdown_settled shutdown_settle(struct shutdown_settle *s, uint64_t now, uint64_t commands, uint32_t waiting, bool synced, bool storage);

// 这一轮没有写完，要不要再同步一次、再等一轮。已经等了 rounds 轮。闪存还在工作才有用；
// urgent 表示电池快没电了：等下去会在写入途中断电，不如现在就收尾。它要在这一轮结束以后再看，等的时候也会变
bool shutdown_wait_more(enum shutdown_settled result, unsigned rounds, bool urgent);

// 可写的卷是否都已卸载。看不到可写的卷还不够：正在卸载的卷不会出现在遍历里，它可能正停在那里。
// 所以先记下可写的卷的编号，要内核报告其中每一个都卸载成功；最后遍历到的也要与内核列表里的一样多。对不上时一律不当作已经卸载
struct shutdown_count {
  uint64_t id[SHUTDOWN_VOLUMES];  // 开始卸载之前可写的卷的编号
  unsigned before;                // 有几个
  uint32_t released;              // 每个卷一位：内核报告它卸载成功。同一个卷报告几次都只算一次
  int listed;                     // 最后一轮卸载结束时内核的列表里还有几个卷。负数表示那一轮还没有做完
  unsigned total, writable;       // 最后一步遍历到的卷，其中可写的
};
void shutdown_count_begin(struct shutdown_count *count);
void shutdown_count_add(struct shutdown_count *count, uint64_t id);
void shutdown_count_released(struct shutdown_count *count, uint64_t id);   // 不是记下的卷时不算
enum shutdown_volumes { SHUTDOWN_UNKNOWN, SHUTDOWN_MOUNTED, SHUTDOWN_UNMOUNTED };
enum shutdown_volumes shutdown_volumes(const struct shutdown_count *count);

// 重启还是关机。howto 是 reboot 系统调用的参数，还没有走到那一步时 known 为 false。
// 不知道时按关机处理：想关机时却自己重新启动，比想重启时要多按一次电源键更糟
bool shutdown_restarts(bool known, int howto);

#ifdef __cplusplus
}
#endif
#endif
