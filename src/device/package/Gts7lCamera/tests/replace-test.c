// 在一个假的磁盘上换文件，让每一步都失败一次，或者在那一步断电。
// gcc -std=gnu11 -Wall -Wextra -Werror -fsanitize=address,undefined tests/replace-test.c Replace.c -o /tmp/t && /tmp/t
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "../Replace.h"

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAILED line %d: %s ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } while (0)

enum { files = 4, most = 256 };
struct disk {
  struct { char name[FILE_PATH]; uint8_t data[most]; size_t size; } file[files];
  int step, bad;                                 // 第 bad 步出问题
  size_t room;                                   // 出问题的那次写入能写进去几个字节
  bool power;                                    // 出问题之后什么都做不了，像断电一样
  bool quiet;                                    // 短写却报告成功
};
static int find(const struct disk *d, const char *name) { for (int i = 0; i < files; i++) if (!strcmp(d->file[i].name, name)) return i; return -1; }
static bool broken(struct disk *d) { const int now = d->step++; return now == d->bad || (d->power && now > d->bad && d->bad >= 0); }

static int same(void *c, const char *path, const struct wanted_file *f) {
  struct disk *d = c;
  const int i = find(d, path);
  if (broken(d)) return 5;
  return i >= 0 && d->file[i].size == f->size && !memcmp(d->file[i].data, f->data, f->size) ? 0 : FILE_DIFFERENT;
}
static int put(void *c, const char *path, const struct wanted_file *f) {
  struct disk *d = c;
  const bool dead = d->power && d->bad >= 0 && d->step > d->bad, bad = broken(d);
  if (dead) return 5;
  int i = find(d, path);
  if (i < 0) { i = find(d, ""); strcpy(d->file[i].name, path); }
  d->file[i].size = bad && d->room < f->size ? d->room : f->size;
  memcpy(d->file[i].data, f->data, d->file[i].size);
  return bad && !d->quiet ? 28 : 0;
}
static int move(void *c, const char *from, const char *to) {
  struct disk *d = c;
  if (broken(d)) return 5;
  const int a = find(d, from), b = find(d, to);
  if (a < 0) return 2;
  if (b >= 0) memset(&d->file[b], 0, sizeof(d->file[b]));
  strcpy(d->file[a].name, to);
  return 0;
}
static int drop(void *c, const char *path) {
  struct disk *d = c;
  if (broken(d)) return 5;
  const int i = find(d, path);
  if (i >= 0) memset(&d->file[i], 0, sizeof(d->file[i]));
  return 0;
}

// 核对时读不出来：前 bad 次失败
static int reads, pauses;
static int flaky(void *c, const char *path, const struct wanted_file *f) { (void)path; (void)f; return reads++ < *(const int *)c ? 5 : f->size ? 0 : FILE_DIFFERENT; }
static void wait_a_little(void) { pauses++; }

int main(void) {
  static const char path[] = "/folder/settings.plist";
  uint8_t old[138], fresh[192], stale[250];
  for (size_t i = 0; i < sizeof(old); i++) old[i] = (uint8_t)(i * 7);
  for (size_t i = 0; i < sizeof(fresh); i++) fresh[i] = (uint8_t)(i * 5 + 1);
  memset(stale, 0xaa, sizeof(stale));
  const size_t sizes[] = {192, 100, 0};          // 变长、变短、清空
  for (unsigned s = 0; s < 3; s++) for (int left = 0; left < 2; left++) for (int bad = -1; bad < 6; bad++) for (int kind = 0; kind < 3; kind++)
    for (size_t room = 0; room <= sizes[s]; room += 16) {
      struct disk d = {.bad = bad, .power = kind == 1, .quiet = kind == 2, .room = room};
      strcpy(d.file[0].name, path);
      memcpy(d.file[0].data, old, d.file[0].size = sizeof(old));
      if (left) { strcpy(d.file[1].name, "/folder/settings.plist.new"); memcpy(d.file[1].data, stale, d.file[1].size = sizeof(stale)); }    // 上次断电留下的
      const struct wanted_file f = {path, fresh, sizes[s], 0600, 501};
      const struct file_steps steps = {&d, same, put, move, drop};
      const int result = file_replace(&steps, &f), i = find(&d, path);
      const bool isOld = i >= 0 && d.file[i].size == sizeof(old) && !memcmp(d.file[i].data, old, sizeof(old));
      const bool isNew = i >= 0 && d.file[i].size == f.size && !memcmp(d.file[i].data, fresh, f.size);
      CHECK(result == FILE_REPLACED ? isNew : result > 0 && isOld, "size %zu, step %d, kind %d, room %zu: %d", sizes[s], bad, kind, room, result);
      if (bad < 0) CHECK(result == FILE_REPLACED && find(&d, "/folder/settings.plist.new") < 0, "%d", result);
      // 修好之后再来一次：一定成功，第三次不用再写
      d.bad = -1;
      const int again = file_replace(&steps, &f);
      CHECK(again == (isNew ? FILE_UNCHANGED : FILE_REPLACED) && file_replace(&steps, &f) == FILE_UNCHANGED, "%d", again);
    }
  char longer[FILE_PATH + 1];
  memset(longer, 'a', FILE_PATH);
  longer[FILE_PATH] = 0;
  for (int n = FILE_PATH; n > FILE_PATH - 8; n--) {
    longer[n] = 0;
    struct disk d = {.bad = -1};
    const struct wanted_file f = {longer, fresh, 10, 0600, 0};
    const int result = file_replace(&(struct file_steps){&d, same, put, move, drop}, &f);
    CHECK(result == (n + 5 <= FILE_PATH ? FILE_REPLACED : 63), "%d characters: %d", n, result);
  }
  for (int size = 0; size < 2; size++) for (int broken = 0; broken < 8; broken++) {
    const struct wanted_file f = {path, fresh, (size_t)size, 0600, 0};
    reads = pauses = 0;
    const int result = file_check(&(struct file_steps){&broken, flaky, NULL, NULL, NULL}, &f, 5, wait_a_little);
    CHECK(result == (broken >= 5 ? 5 : size ? 0 : FILE_DIFFERENT), "%d broken: %d", broken, result);      // 一直读不出来，不能说是相同
    CHECK(reads == (broken >= 5 ? 5 : broken + 1) && pauses == reads - 1, "%d reads, %d pauses", reads, pauses);
  }
  // 以后再核对时只读一次，不等
  for (int broken = 0; broken < 2; broken++) {
    int left = broken;
    reads = 0;
    CHECK(file_check(&(struct file_steps){&left, flaky, NULL, NULL, NULL}, &(struct wanted_file){path, fresh, 1, 0600, 0}, 1, NULL) == (broken ? 5 : 0) && reads == 1, "%d reads", reads);
  }
  puts(failures ? "FAILED" : "all checks passed");
  return failures != 0;
}
