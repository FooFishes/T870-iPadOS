// 独占几个分区，再按标准输入里的命令改写它们：writer <设备> <块数> [<设备> <块数>…]。编译方法同 shrink.c。
//
// 先以独占方式打开全部分区。有一个挂载着，或者有映射设备占着，内核就返回 EBUSY，这时一个字节也没有写。
// 全部占住以后输出 ready。从这时到退出，内核不让别人挂载它们，也不让重新读分区表；所有改动都由这一个进程做。
// 别的程序仍然可以读，所以读回核对用 sha256sum 和 verify。输入结束（脚本退出、连接断开）时退出，分区随之放开。
//
// 每行一个命令，数都以 4096 字节的块为单位，第几个分区从 0 算起。没有收到换行的命令不执行。出错时输出原因并退出：
//   write <第几个> <文件里的起始块> <分区里的起始块> <块数> <文件>
//   discard <第几个> <起始块>     丢弃从这里到 <块数> 为止的内容
//   flush <第几个>                写进闪存，然后输出 done
#include "syscall.h"

#define BLOCK 4096ul
#define CHUNK 256ul   // 每次 1 MiB
#define O_RDWR 02
#define O_EXCL 0200

static char **argument;
static long arguments;

#ifdef HOST_TEST
#include "tests/device.h"
#else
#define BLKDISCARD 0x1277ul
#define BLKGETSIZE64 (2ul << 30 | 8ul << 16 | 0x12ul << 8 | 114)
// 返回打开的设备，或者负的 errno。不是块设备时取不到大小，也算失败
static long claim(const char *path, u64 *size) {
  const long fd = call(OPENAT, -100, (long)path, O_RDWR | O_EXCL, 0);
  if (fd < 0) return fd;
  const long result = call(IOCTL, fd, BLKGETSIZE64, (long)size, 0);
  return result < 0 ? result : fd;
}
static long store(long fd, const char *from, u64 length, u64 at) { return call(PWRITE, fd, (long)from, (long)length, (long)at); }
static long discard(long fd, u64 at, u64 length) {
  u64 range[2] = {at, length};
  return call(IOCTL, fd, BLKDISCARD, (long)range, 0);
}
#endif

static struct { long fd; u64 blocks; } device[4];
static long devices;
static char buffer[CHUNK * BLOCK], input[4096], line[256];
static long input_size, input_at;

static void fail(const char *what, long error) {
  say(what);
  if (error < 0) { say("（errno "); number((u64)-error); say("）"); }
  say("\n");
  finish(error < 0 ? error : -22);
}
static void fail_at(u64 block, const char *what, long error) {
  say("第 "); number(block); say(" 块");
  fail(what, error);
}

// 读一行到 line。输入在一行的开头结束时返回 0
static int next_line(void) {
  for (unsigned n = 0; n < sizeof line; n++) {
    if (input_at == input_size) {
      input_size = call(READ, 0, (long)input, sizeof input, 0);
      input_at = 0;
      if (input_size <= 0) {
        if (n || input_size < 0) fail("命令没有收完整", input_size);
        return 0;
      }
    }
    line[n] = input[input_at++];
    if (line[n] == '\n') { line[n] = 0; return 1; }
  }
  fail("命令太长", 0);
  return 0;
}

// 把 line 按单个空格分开，返回有几个词
static int split(char **word, int most) {
  int count = 0;
  for (char *p = line;; p++) {
    if (count == most) return most + 1;
    word[count++] = p;
    while (*p && *p != ' ') p++;
    if (!*p) return count;
    *p = 0;
  }
}
static int same(const char *a, const char *b) {
  while (*a && *a == *b) a++, b++;
  return *a == *b;
}

static void copy(long to, const char *path, u64 from, u64 at, u64 blocks) {
  const long file = call(OPENAT, -100, (long)path, 0 /* 只读 */, 0);
  if (file < 0) fail("要写的文件打不开", file);
  while (blocks) {
    const u64 n = blocks < CHUNK ? blocks : CHUNK;
    for (u64 done = 0; done < n * BLOCK;) {
      const long got = call(PREAD, file, (long)(buffer + done), (long)(n * BLOCK - done), (long)(from * BLOCK + done));
      if (got <= 0) fail_at(at, "要写的内容没有读满", got);
      done += (u64)got;
    }
    for (u64 done = 0; done < n * BLOCK;) {
      const long put = store(to, buffer + done, n * BLOCK - done, at * BLOCK + done);
      if (put <= 0) fail_at(at + done / BLOCK, "起没有写成", put);
      done += (u64)put;
    }
    from += n;
    at += n;
    blocks -= n;
  }
  call(CLOSE, file, 0, 0, 0);
}

static void run(void) {
  char *word[6];
  const int words = split(word, 6);
  const int write = words == 6 && same(word[0], "write"), drop = words == 3 && same(word[0], "discard"), flush = words == 2 && same(word[0], "flush");
  if (!write && !drop && !flush) fail("不认识的命令", 0);
  const u64 n = decimal(word[1]);
  if (n >= (u64)devices) fail("没有这个分区", 0);
  if (flush) {
    const long result = call(FSYNC, device[n].fd, 0, 0, 0);
    if (result < 0) fail("没有写进闪存", result);
    say("done\n");
    return;
  }
  const u64 at = decimal(word[write ? 3 : 2]), blocks = write ? decimal(word[4]) : 1;
  if (!blocks || at >= device[n].blocks || blocks > device[n].blocks - at) fail("超出了要写的范围", 0);
  if (write) return copy(device[n].fd, word[5], decimal(word[2]), at, blocks);
  const long result = discard(device[n].fd, at * BLOCK, (device[n].blocks - at) * BLOCK);
  if (result < 0) fail("不能丢弃", result);
}

__attribute__((used)) void start(long *stack) {
  arguments = *stack;
  argument = (char **)(stack + 1);
  devices = arguments / 2;
  if (arguments < 3 || arguments % 2 == 0 || devices > (long)(sizeof device / sizeof *device)) fail("参数不对", 0);
  for (long i = 0; i < devices; i++) {
    device[i].blocks = decimal(argument[2 * i + 2]);
    if (!device[i].blocks) fail("参数不对", 0);
  }
  for (long i = 0; i < devices; i++) {
    u64 size = 0;
    device[i].fd = claim(argument[2 * i + 1], &size);
    if (device[i].fd >= 0 && size >= device[i].blocks * BLOCK) continue;
    say(argument[2 * i + 1]);
    fail(device[i].fd == -16 ? " 正在被使用，不能独占" : device[i].fd < 0 ? " 不能独占" : " 太小", device[i].fd < 0 ? device[i].fd : 0);
  }
  say("ready\n");
  while (next_line()) run();
  finish(0);
}
