// 重启记录在闪存里的排列。纯 C，可以在电脑上测试。
//
// 平时整个区域放一条记录。上一次的还没有安全地存成文件时不能盖掉它：把它缩到前一半，这一次的写在后一半，
// 开头用另一种字样，读的人就知道哪一条更新。没有记录的地方开头是 “no record”。末尾用换行填满。
#ifndef GTS7L_LAST_RECORD_H
#define GTS7L_LAST_RECORD_H
#include <stdbool.h>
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
// 最新一条记录里，闪存和各个卷最后的情况。都收尾好了返回 true。结果写进 text，内容是 “storage …, volumes …”
#define LAST_STORAGE "\nstorage: "
#define LAST_VOLUMES "\nvolumes: "
#define LAST_WRITTEN "everything written"
#define LAST_LEFT    "unmounted"
bool last_ended(const uint8_t *area, size_t size, char *text, size_t room);
// 去掉末尾填充的换行之后的长度，留一个换行
size_t last_length(const uint8_t *bytes, size_t size);

// 谁可以写这个区域。旧记录存成文件以后要清空它，这时可能正好在重启。最后的记录一旦接手，清空就不能再开始；
// 清空已经开始时，最后的记录等它做完（很快，只有一次写入），再写在它后面
enum last_state { LAST_OFF, LAST_READY, LAST_CLEARING, LAST_TAKEN };
struct last_gate { uint32_t state; };
void last_ready(struct last_gate *g);
bool last_clear_begin(struct last_gate *g);
void last_clear_end(struct last_gate *g);
// 返回 LAST_TAKEN 表示归调用者了，只会成功一次；LAST_CLEARING 表示要再等一等；LAST_OFF 表示不能写。
// force 为 true 时不再等：panic 时做清空的那个核心可能已经停住
enum last_state last_take(struct last_gate *g, bool force);

#ifdef __cplusplus
}
#endif
#endif
