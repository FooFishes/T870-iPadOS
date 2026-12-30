// 修改系统的设置文件（二进制 plist）里的一项，其余内容不动。与硬件无关，测试见 tests/settings-test.py
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// 把最外层字典里的 key 设为整数 value（0 到 127）。data 里现有 size 个字节，最多可以用 room 个。
// 返回新的大小；与原来相同表示本来就是这个值；0 表示文件的格式不认识或放不下，这时内容没有改变
size_t settings_put(uint8_t *data, size_t size, size_t room, const char *key, uint8_t value);
// 读出同一种值：0 到 127；没有这一项；是别的内容，或者有几个同名的而内容不同；文件的格式不认识
enum { SETTINGS_ABSENT = -1, SETTINGS_OTHER = -2, SETTINGS_UNKNOWN = -3 };
int settings_get(const uint8_t *data, size_t size, const char *key);

// 开机时要不要把「格式」改成 wanted。now 是现在的值。以前改过（或者看到过它已经是 wanted）时留有记录，record 是打开记录文件的结果：
// 0 表示有，ENOENT 表示没有，其他错误表示这次读不到。
// 有记录之后再出现的别的值是用户自己选的，不能改回去；整项消失则是设置被还原，要重新改。读不到时不能当成没有，否则会改掉用户选的
enum settings_step { SETTINGS_KEEP, SETTINGS_CHANGE, SETTINGS_CHOSEN, SETTINGS_WAIT };          // 已经是；要改；用户另有选择；不知道，这次什么也不改
enum settings_step settings_decide(int now, int record, uint8_t wanted);
