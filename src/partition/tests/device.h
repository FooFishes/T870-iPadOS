// writer.c 测试版的“分区”，由 write_system_test.sh 使用：普通文件代替块设备，只在电脑（x86-64）上编译。
// 独占用 flock 代替。测试里假的挂载也要先拿到它，所以能看出独占从什么时候开始、到什么时候结束。<设备>.mounted 存在表示已经挂载着。
// 故障由环境变量指定。WRITE_FAILS：写到这一块时出错。WRITE_LOST：这一块报告成功，内容却不对。
// DISCARD_WRONG：fails 出错；ignored 报告成功，内容却没有变；dies 丢弃后程序就中断；数字是没有丢弃掉的一块
enum { LSEEK = 8, FLOCK = 73, FALLOCATE = 285 };

static const char *setting(const char *name) {
  for (char **p = argument + arguments + 1; *p; p++) {
    const char *a = name, *b = *p;
    while (*a && *a == *b) a++, b++;
    if (!*a && *b == '=' && b[1]) return b + 1;
  }
  return 0;
}
static int fault(const char *name, u64 at, u64 length) {
  const char *value = setting(name);
  return value && decimal(value) >= at / BLOCK && decimal(value) < (at + length) / BLOCK;
}

static long claim(const char *path, u64 *size) {
  char mounted[512];
  unsigned n = 0;
  for (; path[n] && n < 480; n++) mounted[n] = path[n];
  for (const char *p = ".mounted"; *p; p++) mounted[n++] = *p;
  mounted[n] = 0;
  const long fd = call(OPENAT, -100, (long)path, O_RDWR, 0);
  if (fd < 0) return fd;
  if (call(FLOCK, fd, 6 /* 独占，不等待 */, 0, 0) < 0 || call(OPENAT, -100, (long)mounted, 0, 0) >= 0) return -16;
  *size = (u64)call(LSEEK, fd, 0, 2, 0);
  return fd;
}

static long store(long fd, const char *from, u64 length, u64 at) {
  if (fault("WRITE_FAILS", at, length)) return -5;
  const long result = call(PWRITE, fd, (long)from, (long)length, (long)at);
  if (fault("WRITE_LOST", at, length)) call(PWRITE, fd, (long)"z", 1, (long)(decimal(setting("WRITE_LOST")) * BLOCK));
  return result;
}

static long discard(long fd, u64 at, u64 length) {
  const char *wrong = setting("DISCARD_WRONG");
  if (wrong && *wrong == 'f') return -95;
  if (wrong && *wrong == 'i') return 0;
  const long result = call(FALLOCATE, fd, 3 /* 打洞，不改长度 */, (long)at, (long)length);
  if (wrong && *wrong == 'd') finish(-9);
  if (wrong) call(PWRITE, fd, (long)"old", 3, (long)(decimal(wrong) * BLOCK));
  return result;
}
