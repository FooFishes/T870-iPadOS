// 不依赖 C 库的系统调用，给平板（arm64）和电脑（x86-64）用同一份源码
typedef unsigned long u64;

#if defined(__aarch64__)
enum { OPENAT = 56, CLOSE = 57, READ = 63, WRITE = 64, PREAD = 67, PWRITE = 68, FSYNC = 82, SYNCFS = 267, IOCTL = 29, EXIT = 93 };
static long call(long n, long a, long b, long c, long d) {
  register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d;
  __asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
  return x0;
}
__asm__(".globl _start\n_start:\n mov x0, sp\n and sp, x0, #-16\n b start\n");
#elif defined(__x86_64__)
enum { OPENAT = 257, CLOSE = 3, READ = 0, WRITE = 1, PREAD = 17, PWRITE = 18, FSYNC = 74, SYNCFS = 306, IOCTL = 16, EXIT = 60 };
static long call(long n, long a, long b, long c, long d) {
  register long r10 __asm__("r10") = d;
  __asm__ volatile("syscall" : "+a"(n) : "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
  return n;
}
__asm__(".globl _start\n_start:\n mov %rsp, %rdi\n and $-16, %rsp\n call start\n");
#endif

static void finish(long result) { for (;;) call(EXIT, result < 0 ? -result : 0, 0, 0, 0); }

#define SHARED static __attribute__((unused))
SHARED void say(const char *text) {
  long n = 0;
  while (text[n]) n++;
  call(WRITE, 1, (long)text, n, 0);
}
SHARED void number(u64 value) {
  char text[24], *p = text + sizeof text;
  *--p = 0;
  do *--p = (char)('0' + value % 10); while (value /= 10);
  say(p);
}
// 十进制的参数。有别的字符，或者大得不合理时结束程序
SHARED u64 decimal(const char *p) {
  u64 value = 0;
  if (!*p) finish(-22);
  for (; *p; p++) {
    if (*p < '0' || *p > '9' || value > 1ul << 50) finish(-22);
    value = value * 10 + (u64)(*p - '0');
  }
  return value;
}
