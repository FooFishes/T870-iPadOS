// 改分区之前独立核对整套方案，差一块也不行。只读，在方案目录里运行：
//   layout before|after <文件系统现在的块数> <磁盘字节数> <userdata 起始扇区> <userdata 字节数> <plan.env 里的八个数，按原来的顺序>
// before 是缩小之前，after 是缩小之后；前面四个数来自平板，不来自方案。
// 从 primary、backup 的 .before 和 .after 以及 super.before 重新算一遍，不用 plan.py 的结论，再和这些数逐个比较。
// SHA256SUMS 只能说明文件没有坏：把两次规划的文件混在一起再重新算一份清单，它照样通过。
// 退出码 0 表示全部相符，其他情况先写出原因。编译方法同 shrink.c
#include "syscall.h"

#define BLOCK 4096ul
#define SEGMENT 512ul   // F2FS 每段的块数，新分区也按它对齐
#define ENTRIES 128ul
typedef unsigned char u8;

struct side { u8 primary[6 * BLOCK], backup[5 * BLOCK]; };   // 保护分区表、表头、四块表项；四块表项、表头
static struct side old, new;
static u8 super[2 * BLOCK];

static void fail(const char *text) {
  say("方案不对："); say(text); say("\n");
  finish(-1);
}
static void expect(u64 is, u64 wanted, const char *text) {
  if (is == wanted) return;
  say("方案不对："); say(text); say("是 "); number(is); say("，应当是 "); number(wanted); say("\n");
  finish(-1);
}

static u64 le(const u8 *p, int bytes) {
  u64 value = 0;
  while (bytes--) value = value << 8 | p[bytes];
  return value;
}
static int same(const u8 *a, const u8 *b, u64 length) {
  for (u64 i = 0; i < length; i++) if (a[i] != b[i]) return 0;
  return 1;
}
static int empty(const u8 *p, u64 length) {
  while (length--) if (*p++) return 0;
  return 1;
}
static unsigned crc32(const u8 *p, u64 length, u64 hole) {   // hole 起的 4 个字节当作 0；不需要时写 length
  unsigned crc = ~0u;
  for (u64 i = 0; i < length; i++) {
    crc ^= i - hole < 4 ? 0 : p[i];
    for (int k = 0; k < 8; k++) crc = crc >> 1 ^ (crc & 1 ? 0xedb88320u : 0);
  }
  return ~crc;
}

// 文件要正好这么长
static void load(const char *name, u8 *to, u64 size) {
  const long fd = call(OPENAT, -100, (long)name, 0 /* 只读 */, 0);
  u64 at = 0;
  u8 more;
  if (fd < 0) { say(name); fail(" 打不开"); }
  for (long n; at < size && (n = call(READ, fd, (long)(to + at), (long)(size - at), 0)) > 0;) at += (u64)n;
  if (at != size || call(READ, fd, (long)&more, 1, 0) != 0) { say(name); fail(" 的长度不对"); }
}

// 一份分区表自己是完整的，而且写着它应当在的位置
static void check_table(const u8 *head, const u8 *entries, u64 this, u64 other, u64 table) {
  const u64 count = le(head + 80, 4);
  if (!same(head, (const u8 *)"EFI PART", 8) || le(head + 12, 4) != 92 || le(head + 84, 4) != 128 || !count || count > ENTRIES) fail("分区表头不对");
  if (crc32(head, 92, 16) != le(head + 16, 4) || crc32(entries, count * 128, count * 128) != le(head + 88, 4)) fail("分区表的校验和不对");
  if (le(head + 24, 8) != this || le(head + 32, 8) != other || le(head + 72, 8) != table) fail("分区表不是这个位置的");
}

// 主表和备表互相一致。返回磁盘最后一块
static u64 check_side(const struct side *s) {
  const u8 *head = s->primary + BLOCK, *copy = s->backup + 4 * BLOCK;
  const u64 last = le(head + 32, 8);
  check_table(head, s->primary + 2 * BLOCK, 1, last, 2);
  check_table(copy, s->backup, last, 1, last - 4);
  if (!same(s->primary + 2 * BLOCK, s->backup, 4 * BLOCK)) fail("主表和备表的内容不同");
  if (!same(head + 40, copy + 40, 32) || le(head + 80, 4) != le(copy + 80, 4)) fail("主表和备表的表头不同");
  return last;
}

static const u8 *entry(const struct side *s, u64 i) { return s->backup + i * 128; }
static u64 first_of(const u8 *e) { return le(e + 32, 8); }
static u64 last_of(const u8 *e) { return le(e + 40, 8); }
static int named(const u8 *e, const char *name) {
  for (u64 i = 0; i < 36; i++) {
    if (le(e + 56 + 2 * i, 2) != (u8)name[i]) return 0;
    if (!name[i]) return 1;
  }
  return 0;
}

// 两张表只有 userdata 的终点和四个新的项不同。返回 userdata 是第几项
static u64 check_change(u64 usable_first, u64 usable_last) {
  static const char wanted[4][16] = {"ipados-os", "ipados-systemos", "ipados-hashes", "ipados-data"};
  u64 user = ENTRIES, added = 0;
  for (u64 i = 0; i < ENTRIES; i++) {
    if (!named(entry(&old, i), "userdata")) continue;
    if (user != ENTRIES) fail("不止一个 userdata");
    user = i;
  }
  if (user == ENTRIES) fail("没有 userdata");
  const u8 *was = entry(&old, user), *now = entry(&new, user);
  if (!same(was, now, 40) || !same(was + 48, now + 48, 80)) fail("userdata 除了终点还有别的改动");
  u64 at = last_of(now) + 1;    // 下一个新分区应当从这里开始
  if (first_of(now) < usable_first || at <= first_of(now) || at > last_of(was)) fail("userdata 的终点不对");
  for (u64 i = 0; i < ENTRIES; i++) {
    const u8 *a = entry(&old, i), *b = entry(&new, i);
    if (i == user) continue;
    if (same(a, b, 128)) {
      if (!empty(a, 16) && (first_of(a) > last_of(a) || last_of(a) >= first_of(was))) fail("别的分区与 userdata 重叠");
      continue;
    }
    if (!empty(a, 128)) fail("改动了别的分区");
    if (added == 4 || i >= le(new.primary + BLOCK + 80, 4) || !named(b, wanted[added])) fail("新增的分区不对");
    expect(first_of(b), at, "新分区的起点");
    if (at % SEGMENT || last_of(b) < at || last_of(b) > usable_last) fail("新分区的范围不对");
    at = last_of(b) + 1;
    added++;
  }
  if (added != 4) fail("新增的分区不是四个");
  return user;
}

__attribute__((used)) void start(long *stack) {
  char **argument = (char **)(stack + 1);
  if (*stack != 14) finish(-22);
  const int shrunk = argument[1][0] == 'a';
  u64 value[12];
  for (int i = 0; i < 12; i++) value[i] = decimal(argument[2 + i]);
  const u64 filesystem = value[0], *given = value + 4;
  load("primary.before", old.primary, sizeof old.primary);
  load("backup.before", old.backup, sizeof old.backup);
  load("primary.after", new.primary, sizeof new.primary);
  load("backup.after", new.backup, sizeof new.backup);
  load("super.before", super, sizeof super);

  const u64 last = check_side(&old);
  expect(check_side(&new), last, "新分区表里磁盘的最后一块");
  // 表头只有两个校验和不同，磁盘的编号和可用范围都不变
  const u8 *a = old.primary + BLOCK, *b = new.primary + BLOCK;
  if (!same(old.primary, new.primary, BLOCK) || !same(a, b, 16) || !same(a + 20, b + 20, 68) || !same(a + 92, b + 92, BLOCK - 92)) fail("表头有别的改动");
  const u64 user = check_change(le(a + 40, 8), le(a + 48, 8));
  const u64 first = first_of(entry(&old, user)), before = last_of(entry(&old, user)) - first + 1, limit = last_of(entry(&new, user)) - first + 1;

  // 平板上的磁盘和 userdata 就是分区表里写的
  expect(value[1], (last + 1) * BLOCK, "磁盘的字节数");
  expect(value[2], first * (BLOCK / 512), "userdata 的起始扇区");
  expect(value[3], before * BLOCK, "userdata 的字节数");

  // 内核按整段去掉末尾，不足一段的零头保留在新的大小里
  if (!same(super + 1024, super + BLOCK + 1024, 3072) || le(super + 1024, 4) != 0xF2F52010) fail("super.before 不是两份相同的超级块");
  const u64 blocks = le(super + 1024 + 36, 8);
  if (blocks > before || blocks <= limit || limit <= SEGMENT) fail("userdata 的大小与文件系统对不上");
  const u64 request = (limit - blocks % SEGMENT) / SEGMENT * SEGMENT, expected = blocks - (blocks - request) / SEGMENT * SEGMENT;
  expect(filesystem, shrunk ? expected : blocks, "文件系统现在的块数");
  if (!request || request > expected || first + expected - 1 > last_of(entry(&new, user))) fail("缩小后的文件系统超出 userdata");

  expect(given[0], (last + 1) * BLOCK, "DISK_BYTES ");
  expect(given[1], last - 4, "BACKUP_AT ");
  expect(given[2], first, "USER_AT ");
  expect(given[3], before * BLOCK, "USER_BYTES ");
  expect(given[4], limit, "LIMIT ");
  expect(given[5], blocks, "FILESYSTEM ");
  expect(given[6], request, "REQUEST ");
  expect(given[7], expected, "EXPECTED ");
  finish(0);
}
