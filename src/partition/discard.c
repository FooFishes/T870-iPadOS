// 丢弃整个块设备的内容：discard <设备>。退出码是 errno，0 表示成功。编译方法同 shrink.c。
// 调用者负责确认设备是哪个分区（见 write-system.sh）
#include "syscall.h"

#define BLKDISCARD 0x1277ul
#define BLKGETSIZE64 (2ul << 30 | 8ul << 16 | 0x12ul << 8 | 114)

__attribute__((used)) void start(long *stack) {
  if (*stack != 2) finish(-22);
  long fd = call(OPENAT, -100, ((long *)(stack + 1))[1], 2 /* 读写 */, 0);
  if (fd < 0) finish(fd);
  u64 range[2] = {0, 0};
  long result = call(IOCTL, fd, BLKGETSIZE64, (long)&range[1], 0);
  if (result >= 0) result = call(IOCTL, fd, BLKDISCARD, (long)range, 0);
  finish(result);
}
