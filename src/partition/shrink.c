// 让内核在线缩小已挂载的 F2FS：shrink <挂载点> <目标块数>。退出码是 errno，0 表示成功。
// 空间搬移和元数据更新都由内核完成（F2FS_IOC_RESIZE_FS），这里不碰磁盘。
// 不依赖 C 库，所以同一份源码既能给平板（arm64）用，也能在电脑（x86-64）上演练：
//   clang --target=aarch64-linux-gnu -nostdlib -static -ffreestanding -fuse-ld=lld -O2 shrink.c -o shrink
#include "syscall.h"

#define F2FS_IOC_RESIZE_FS (1ul << 30 | 8ul << 16 | 0xf5ul << 8 | 16)   // _IOW(0xf5, 16, __u64)

__attribute__((used)) void start(long *stack) {
  char **argument = (char **)(stack + 1);
  u64 blocks = 0;
  if (*stack != 3) finish(-22);
  for (const char *p = argument[2]; *p; p++) {
    if (*p < '0' || *p > '9' || blocks > 1ul << 40) finish(-22);
    blocks = blocks * 10 + (u64)(*p - '0');
  }
  if (!blocks || blocks % 512) finish(-22);
  long fd = call(OPENAT, -100, (long)argument[1], 0 /* 只读 */, 0);
  if (fd < 0) finish(fd);
  long result = call(SYNCFS, fd, 0, 0, 0);
  if (result >= 0) result = call(IOCTL, fd, F2FS_IOC_RESIZE_FS, (long)&blocks, 0);
  if (result >= 0) result = call(SYNCFS, fd, 0, 0, 0);
  finish(result);
}
