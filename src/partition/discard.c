// 丢弃块设备第 <保留> 块以后的内容：discard <设备> <设备的块数> <保留>。退出码是 errno，0 表示成功。编译方法同 shrink.c。
// 以独占方式打开：设备挂载着，或者有映射设备占着时，内核返回 EBUSY。块数与设备不符也不动。
// 调用者负责确认设备是哪个分区，并且先把保留的部分写好（见 write-system.sh）
#include "syscall.h"

#define BLOCK 4096ul
#define BLKDISCARD 0x1277ul
#define BLKGETSIZE64 (2ul << 30 | 8ul << 16 | 0x12ul << 8 | 114)
#define O_RDWR 02
#define O_EXCL 0200

__attribute__((used)) void start(long *stack) {
  char **argument = (char **)(stack + 1);
  if (*stack != 4) finish(-22);
  const u64 blocks = decimal(argument[2]), keep = decimal(argument[3]);
  if (keep >= blocks) finish(-22);
  const long fd = call(OPENAT, -100, (long)argument[1], O_RDWR | O_EXCL, 0);
  if (fd < 0) finish(fd);
  u64 size = 0, range[2] = {keep * BLOCK, (blocks - keep) * BLOCK};
  long result = call(IOCTL, fd, BLKGETSIZE64, (long)&size, 0);
  if (result >= 0 && size != blocks * BLOCK) result = -22;
  if (result >= 0) result = call(IOCTL, fd, BLKDISCARD, (long)range, 0);
  finish(result);
}
