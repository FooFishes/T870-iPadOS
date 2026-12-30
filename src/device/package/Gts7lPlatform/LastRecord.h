// 重启记录在闪存里的排列。纯 C，可以在电脑上测试。
//
// 平时整个区域放一条记录。上一次的还没有安全地存成文件时不能盖掉它：把它缩到前一半，这一次的写在后一半，
// 开头用另一种字样，读的人就知道哪一条更新。没有记录的地方开头是 “no record”。末尾用换行填满。
#ifndef GTS7L_LAST_RECORD_H
#define GTS7L_LAST_RECORD_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LAST_FIRST   "restart type "
#define LAST_LATER   "later restart type "    // 后一半的记录
#define LAST_CONSOLE "\n---- console\n"       // 之后是控制台日志，越靠后越新

// 最新一条记录从哪里开始，没有记录时返回 size
size_t last_newest(const uint8_t *area, size_t size);
// 把最新的一条放到前一半，放不下时去掉控制台日志里较早的部分。没有记录时什么都不做
void last_keep(uint8_t *area, size_t size);
// 去掉末尾填充的换行之后的长度，留一个换行
size_t last_length(const uint8_t *bytes, size_t size);

#ifdef __cplusplus
}
#endif
#endif
