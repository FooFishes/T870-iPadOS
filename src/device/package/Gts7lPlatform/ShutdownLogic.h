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
};

struct shutdown_watch {
  uint64_t began, moved;       // 开始的时刻，最近一次有进展的时刻，毫秒
  uint64_t mark;               // 上次看到的进展：完成的闪存命令数、关机的阶段等合成的一个数，变了就是有进展
  uint32_t limit;              // 期限，毫秒。0 表示没有期限
};

void shutdown_watch_begin(struct shutdown_watch *w, uint64_t now, uint32_t limit_ms, uint64_t mark);
// 该由计时的一方收尾时返回 true。storage 为 false 表示闪存已经不能用，再等也写不进去
bool shutdown_watch_expired(struct shutdown_watch *w, uint64_t now, uint64_t mark, bool storage);

// 重启还是关机。howto 是 reboot 系统调用的参数，还没有走到那一步时 known 为 false。
// 不知道时按关机处理：想关机时却自己重新启动，比想重启时要多按一次电源键更糟
bool shutdown_restarts(bool known, int howto);

#ifdef __cplusplus
}
#endif
#endif
