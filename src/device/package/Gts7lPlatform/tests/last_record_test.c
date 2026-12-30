// LastRecord 的电脑端测试
#include "LastRecord.h"
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("失败 %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)

enum { SIZE = 64 * 4096, HALF = SIZE / 2 };
static uint8_t area[SIZE];

// 写一条记录：开头、panic 信息，然后是编了号的控制台日志，一直写到 to
static void record(size_t at, size_t to, const char *first, int number, int panic, char letter) {
  char *text = (char *)area + at;
  size_t used = (size_t)sprintf(text, "%s%d after 9 s\nstorage: %c\n---- panic\n", first, number, letter);
  memset(text + used, 'p', (size_t)panic); used += (size_t)panic;
  used += (size_t)sprintf(text + used, LAST_CONSOLE);
  for (int line = 0; at + used + 20 < to; line++) used += (size_t)sprintf(text + used, "%c line %d\n", letter, line);
  memset(text + used, '\n', to - at - used);
}
static bool has(const char *text, size_t from, size_t to) { return memmem(area + from, to - from, text, strlen(text)) != 0; }

int main(void) {
  char last[32];
  // 没有记录
  memset(area, '\n', SIZE); memcpy(area, "no record, boot 12", 18);
  static uint8_t before[SIZE]; memcpy(before, area, SIZE);
  CHECK(last_newest(area, SIZE) == SIZE);
  last_keep(area, SIZE); CHECK(!memcmp(before, area, SIZE));
  // 短的一条原样留下
  record(0, 4000, LAST_FIRST, 1, 10, 'a'); memset(area + 4000, '\n', SIZE - 4000); memcpy(before, area, SIZE);
  last_keep(area, SIZE);
  CHECK(!memcmp(before, area, SIZE) && last_newest(area, SIZE) == 0 && last_length(area, SIZE) < 4000);
  // 占满整个区域的：开头、panic 信息和最新的日志都在前一半，后一半空出来
  for (int panic = 0; panic <= SIZE / 4; panic += SIZE / 4) {
    record(0, SIZE, LAST_FIRST, 3, panic, 'a');
    const size_t length = last_length(area, SIZE);
    memcpy(last, area + length - 14, 14);
    last_keep(area, SIZE);
    CHECK(last_newest(area, SIZE) == 0 && has("storage: a", 0, 200) && has("[older lines left out]", 0, HALF) && !has("a line 5\n", 0, HALF));
    CHECK(!memcmp(area + HALF - 14, last, 14) && last_length(area, SIZE) == HALF && has(LAST_CONSOLE, 0, HALF));
    int left = 0; for (size_t i = 0; i < HALF; i++) left += area[i] == 'p';
    CHECK(left >= panic);
  }
  // 前一半还没有取走，后一半又写了一条：后一条更新，再缩一次时留下它
  record(HALF, SIZE, LAST_LATER, 7, 100, 'b');
  CHECK(last_newest(area, SIZE) == HALF && has("storage: a", 0, HALF) && has("storage: b", HALF, SIZE));
  memcpy(last, area + last_length(area, SIZE) - 14, 14);
  last_keep(area, SIZE);
  CHECK(last_newest(area, SIZE) == 0 && !memcmp(area, "restart type 7 after", 20) && has("storage: b", 0, 200) && !has("storage: a", 0, SIZE) && !has("line", HALF, SIZE));
  CHECK(!memcmp(area + last_length(area, SIZE) - 14, last, 14));
  // 找不到日志的开头，也不越界
  memset(area, 'x', SIZE); memcpy(area, LAST_FIRST, sizeof LAST_FIRST - 1);
  last_keep(area, SIZE); CHECK(area[HALF - 1] == 'x' && area[HALF] == '\n' && area[SIZE - 1] == '\n');
  memset(area, '\n', SIZE); CHECK(last_length(area, SIZE) == 1);
  // 上一次收尾好了没有
  static const struct { const char *text; bool clean; const char *told; } ends[] = {
    {LAST_FIRST "0 after 9 s\nended by: the system\nstorage: everything written\nvolumes: unmounted\n---- panic\n", true, "storage everything written, volumes unmounted"},
    {LAST_FIRST "0 after 9 s\nended by: the system\nstorage: everything written\nvolumes: unmounted?\n---- panic\n", false, "storage everything written, volumes unmounted?"},
    {LAST_FIRST "0 after 9 s\nended by: the system\nstorage: everything\nvolumes: unmounted\n---- panic\n", false, "storage everything, volumes unmounted"},
    {LAST_FIRST "1 after 9 s\nended by: autoreset\nstorage: everything written\nvolumes: in use\n---- panic\n", false, "storage everything written, volumes in use"},
    {LAST_FIRST "1 after 9 s\nstorage: requests did not stop\nvolumes: unmounting volumes\n", false, "storage requests did not stop, volumes unmounting volumes"},
    {LAST_FIRST "1 after 9 s\nvolumes: unmounted\n", false, "volumes unmounted"},
    {LAST_FIRST "1 after 9 s", false, ""}, {"no record, boot 12", false, ""}};
  for (unsigned i = 0; i < sizeof ends / sizeof *ends; i++) {
    char told[200], little[24];
    memset(area, '\n', SIZE); memcpy(area, ends[i].text, strlen(ends[i].text));
    CHECK(last_ended(area, SIZE, told, sizeof told) == ends[i].clean && !strcmp(told, ends[i].told));
    CHECK(last_ended(area, SIZE, little, sizeof little) == ends[i].clean && strlen(little) < sizeof little && !strncmp(little, ends[i].told, strlen(little)));
  }
  // 两条都在时看更新的那一条
  memset(area, '\n', SIZE); memcpy(area, ends[0].text, strlen(ends[0].text));
  const char *const later = LAST_LATER "7 after 1 s\nstorage: x\nvolumes: y\n";
  memcpy(area + HALF, later, strlen(later));
  char told[200];
  CHECK(!last_ended(area, SIZE, told, sizeof told) && !strcmp(told, "storage x, volumes y"));
  // 清空旧记录和重启赶在一起。没有准备好时不能写；接手以后不能再清空；正在清空时先等，等不到才强行接手
  struct last_gate g = {0};
  CHECK(last_take(&g, false) == LAST_OFF && last_take(&g, true) == LAST_OFF && !last_clear_begin(&g));
  last_ready(&g);
  CHECK(last_take(&g, false) == LAST_TAKEN && !last_clear_begin(&g) && last_take(&g, true) == LAST_OFF);
  g.state = LAST_OFF; last_ready(&g);
  CHECK(last_clear_begin(&g) && last_take(&g, false) == LAST_CLEARING);
  last_clear_end(&g);
  CHECK(last_take(&g, false) == LAST_TAKEN);
  last_clear_end(&g); last_ready(&g);
  CHECK(last_take(&g, false) == LAST_OFF);
  g.state = LAST_OFF; last_ready(&g); last_clear_begin(&g);
  CHECK(last_take(&g, true) == LAST_TAKEN);
  last_clear_end(&g); CHECK(last_take(&g, true) == LAST_OFF && !last_clear_begin(&g));
  printf("%s：%d 项检查，%d 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
