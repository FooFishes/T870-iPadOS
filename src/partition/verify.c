// 逐块核对整个分区：verify <分区> <块数> <data.bin> <runs>。编译方法同 shrink.c，只读。
// runs 每行是“起始块 块数”，按升序；data.bin 依次是这些块的内容。没有列出的块必须全为 0。
// 分区要读满指定的块数，data.bin 要正好用完。退出码 0 表示全部相符，其他情况先写出原因
#include "syscall.h"

#define BLOCK 4096ul
#define CHUNK 256ul   // 每次 1 MiB
static u64 disk[CHUNK * BLOCK / 8], data[CHUNK * BLOCK / 8];
static char list[4096];
static long list_fd, list_size, list_at;

static void say(const char *text) {
  long n = 0;
  while (text[n]) n++;
  call(WRITE, 1, (long)text, n, 0);
}

static void number(u64 value) {
  char text[24], *p = text + sizeof text;
  *--p = 0;
  do *--p = (char)('0' + value % 10); while (value /= 10);
  say(p);
}

static void fail(const char *text, u64 block) {
  say("第 "); number(block); say(" 块："); say(text); say("\n");
  finish(-1);
}

// 读满 blocks 块
static void fill(long fd, u64 *to, u64 blocks, const char *problem, u64 block) {
  char *p = (char *)to;
  for (long left = (long)(blocks * BLOCK); left;) {
    const long n = call(READ, fd, (long)p, left, 0);
    if (n <= 0) fail(problem, block);
    p += n;
    left -= n;
  }
}

static int next(void) {
  if (list_at == list_size) {
    list_size = call(READ, list_fd, (long)list, sizeof list, 0);
    list_at = 0;
    if (list_size < 0) finish(list_size);
    if (!list_size) return -1;
  }
  return list[list_at++];
}

// 读一个数。文件结束时返回 0，其他格式都算错
static int parse(u64 *value, char last) {
  int c = next();
  if (c < 0 && last == ' ') return 0;
  *value = 0;
  if (c < '0' || c > '9') finish(-22);
  for (; c >= '0' && c <= '9'; c = next()) {
    if (*value > 1ul << 40) finish(-22);
    *value = *value * 10 + (u64)(c - '0');
  }
  if (c != last) finish(-22);
  return 1;
}

__attribute__((used)) void start(long *stack) {
  char **argument = (char **)(stack + 1);
  u64 blocks = 0, first = 0, count = 0, end = 0;
  if (*stack != 5) finish(-22);
  for (const char *p = argument[2]; *p; p++) {
    if (*p < '0' || *p > '9' || blocks > 1ul << 40) finish(-22);
    blocks = blocks * 10 + (u64)(*p - '0');
  }
  const long fd = call(OPENAT, -100, (long)argument[1], 0 /* 只读 */, 0), packed = call(OPENAT, -100, (long)argument[3], 0, 0);
  list_fd = call(OPENAT, -100, (long)argument[4], 0, 0);
  if (!blocks) finish(-22);
  if (fd < 0 || packed < 0 || list_fd < 0) finish(fd < 0 ? fd : packed < 0 ? packed : list_fd);
  int more = 1;
  for (u64 at = 0; at < blocks;) {
    if (more && !count) {   // 下一段
      more = parse(&first, ' ') && parse(&count, '\n');
      if (more && (!count || first < end || first + count > blocks)) finish(-22);
      if (more) end = first + count;
    }
    const int inside = more && at >= first;
    u64 n = blocks - at < CHUNK ? blocks - at : CHUNK;
    if (inside && n > count) n = count;
    if (more && !inside && n > first - at) n = first - at;
    fill(fd, disk, n, "分区读不出来", at);
    if (inside) { fill(packed, data, n, "data.bin 不完整", at); count -= n; }
    for (u64 i = 0; i < n * BLOCK / 8; i++)
      if (disk[i] != (inside ? data[i] : 0)) fail(inside ? "内容与写入的不同" : "应当全为 0", at + i * 8 / BLOCK);
    at += n;
  }
  if (count || (more && next() >= 0)) finish(-22);
  if (call(READ, packed, (long)data, 1, 0) != 0) { say("data.bin 有多余的内容\n"); finish(-1); }
  say("相符\n");
  finish(0);
}
