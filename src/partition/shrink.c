// 让内核在线缩小已挂载的 F2FS：shrink <挂载点> <目标块数>。退出码是 errno，0 表示成功。
// 空间搬移和元数据更新都由内核完成（F2FS_IOC_RESIZE_FS），这里不碰磁盘。
// 不依赖 C 库，所以同一份源码既能给平板（arm64）用，也能在电脑（x86-64）上演练：
//   clang --target=aarch64-linux-gnu -nostdlib -static -ffreestanding -fuse-ld=lld -O2 shrink.c -o shrink
typedef unsigned long u64;

#if defined(__aarch64__)
enum { OPENAT = 56, SYNCFS = 267, IOCTL = 29, EXIT = 93, WRITE = 64 };
static long call(long n, long a, long b, long c, long d) {
  register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d;
  __asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
  return x0;
}
__asm__(".globl _start\n_start:\n mov x0, sp\n and sp, x0, #-16\n b start\n");
#elif defined(__x86_64__)
enum { OPENAT = 257, SYNCFS = 306, IOCTL = 16, EXIT = 60, WRITE = 1 };
static long call(long n, long a, long b, long c, long d) {
  register long r10 __asm__("r10") = d;
  __asm__ volatile("syscall" : "+a"(n) : "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
  return n;
}
__asm__(".globl _start\n_start:\n mov %rsp, %rdi\n and $-16, %rsp\n call start\n");
#endif

#define F2FS_IOC_RESIZE_FS (1ul << 30 | 8ul << 16 | 0xf5ul << 8 | 16)   // _IOW(0xf5, 16, __u64)

static void finish(long result) { for (;;) call(EXIT, result < 0 ? -result : 0, 0, 0, 0); }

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
