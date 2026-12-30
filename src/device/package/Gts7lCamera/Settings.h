// 修改系统的设置文件（二进制 plist）里的一项，其余内容不动。与硬件无关，测试见 tests/settings-test.py
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// 把最外层字典里的 key 设为整数 value（0 到 127）。data 里现有 size 个字节，最多可以用 room 个。
// 返回新的大小；与原来相同表示本来就是这个值；0 表示文件的格式不认识或放不下，这时内容没有改变
size_t settings_put(uint8_t *data, size_t size, size_t room, const char *key, uint8_t value);
