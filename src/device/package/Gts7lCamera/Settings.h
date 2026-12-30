// 修改系统的设置文件（二进制 plist）里的一项，其余内容不动。与硬件无关，测试见 tests/settings-test.py
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// 把最外层字典里的 key 设为整数 value（0 到 127）。data 里现有 size 个字节，最多可以用 room 个。
// 返回新的大小；与原来相同表示本来就是这个值；0 表示文件的格式不认识或放不下，这时内容没有改变
size_t settings_put(uint8_t *data, size_t size, size_t room, const char *key, uint8_t value);

// 一项原来的值，按文件里的原样保存，这样才能恢复：没有这一项；种类和内容（raw 是对象在文件里的字节）；说不清（文字、数组等放不下的，或者有几个同名的而内容不同）
enum { VALUE_ABSENT, VALUE_RAW, VALUE_OTHER };
struct settings_value { uint8_t kind, size, raw[17]; };
bool settings_get(const uint8_t *data, size_t size, const char *key, struct settings_value *value);          // 返回假：文件的格式不认识
bool settings_is(const struct settings_value *value, uint8_t wanted);         // 应用读到的是不是 wanted：各种宽度的整数都算，「是」和「否」当作 1 和 0

// 改设置之前先记下原来的值，改完再记一次「完成」。中途断电时，下次开机从记录知道做到了哪一步。记录是文字：
//   state: started 或 finished
//   format before: 不超过 255 的整数写成十进制；其他种类写成 raw 和十六进制；没有时写 not set；说不清时写 other
//   upgrade before: 同上
// 以前的记录没有第一行，是改完之后才写的，相当于 finished；更早的只有 format 一行。原来的 other 已经无法恢复
enum { SETTINGS_KEYS = 2, SETTINGS_RECORD = 160 };
struct settings_record { bool finished; struct settings_value before[SETTINGS_KEYS]; };
size_t settings_record_write(const struct settings_record *r, char text[SETTINGS_RECORD]);
void settings_record_read(const char *text, size_t size, struct settings_record *r);                          // 看不懂的当作 finished，以免改掉用户选的

// 开机时把 keys 里的几项改成 wanted，第一项是用户能选的「格式」，第二项随它一起改。只改一次，之后用户自己选的不再改回去：
// 没有记录：第一次。记录是 finished：第一项的别的值都是用户选的；整项消失则是设置被还原，要重新改。
// 记录是 started：值还是原来的，说明没有来得及改，接着改；已经是 wanted，说明只差最后的记录；别的值是用户选的。
//   两项写在同一个文件里，一起换上去。所以第二项已经改好而第一项还是原来的值，也是用户后来选回去的。
// 记录读不出来时不能当成没有，否则会改掉用户选的。原来的值记不下来时也不改，因为以后恢复不了
enum settings_step { SETTINGS_KEEP, SETTINGS_CHANGED, SETTINGS_CHOSEN, SETTINGS_WAIT, SETTINGS_LEFT, SETTINGS_FAILED };       // 本来就是；改了；用户另有选择；不知道，这次什么也不改；记不下来，不改；出错
struct settings_steps {                      // 都返回 0 或错误码，返回时已经落盘
  void *context;
  int (*save_record)(void *context, const char *text, size_t size);
  int (*save_settings)(void *context, const uint8_t *data, size_t size);
};
struct settings_job {
  const char *keys[SETTINGS_KEYS];
  uint8_t wanted;
  uint8_t *data;                             // 设置文件的内容，会被改写
  size_t size, room, most;                   // 现有多少；放得下多少；写出去的最多多少
  int record_error;                          // 读记录的结果：0 或错误码，ENOENT 表示还没有记录
  const char *record;
  size_t record_size;
  // 以下是结果
  bool on;                                   // 第一项现在是 wanted
  int error, unfinished;                     // 出错的原因；unfinished：最后的记录没有写成，下次开机再写
  struct settings_value now[SETTINGS_KEYS];  // 改之前的值
};
enum settings_step settings_apply(const struct settings_steps *steps, struct settings_job *job);
size_t settings_text(const struct settings_value *value, char text[40]);
