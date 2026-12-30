// 把一个文件放进文件夹，不损坏原来的同名文件。纯 C，设备上和主机测试共用。
#ifndef IMPORT_FILE_H
#define IMPORT_FILE_H
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

// 一次导入走到了哪一步。主线程取消，后台线程推进，两边都只用下面的函数改，所以“取消成功”和“已经导入”只会有一个成立
enum import_step {
    IMPORT_COPYING = 0, // 提交之前，可以取消
    IMPORT_STOPPED,     // 没有导入：取消了，或者出错了
    IMPORT_FINISHING,   // 正在改名，不能取消，也还不知道成不成
    IMPORT_FINISHING_ONLY, // 同上，但是用户已经取消，导入之后不再安装
    IMPORT_IMPORTED,    // 已经导入，还没有开始安装
    IMPORT_ONLY,        // 已经导入，来不及取消，只是不再安装
    IMPORT_INSTALLING,  // 已经导入并开始安装，不能取消
};
struct import_task { _Atomic int step; };

// 取消，返回取消之后在哪一步
enum import_step import_cancel(struct import_task *task);
// 开始安装之前调用。返回 false 时不能安装：没有导入，或者用户已经取消
bool import_begin_install(struct import_task *task);

enum import_result {
    IMPORT_OK = 0,
    IMPORT_BAD_NAME,    // 文件名不能用
    IMPORT_SOURCE,      // 来源读不出，或者读到的长度不对
    IMPORT_SPACE,       // 空间不足
    IMPORT_WRITE,       // 其他写入错误
    IMPORT_MISMATCH,    // 写完读回与来源不同
    IMPORT_CANCELLED,
};

// 每复制或核对一段调用一次
typedef void (*import_progress)(void *context, uint64_t done, uint64_t total);

// 先写到同一文件夹里的临时文件，读回核对，再改名成 name。没有返回 IMPORT_OK 时，原来的同名文件一定不变，也不留下临时文件。
// 来源就是那个文件本身时不用复制。改名前的一刻是提交点：之前取消都返回 IMPORT_CANCELLED，之后取消只能不再安装，
// 有没有导入以返回值为准，改名也可能失败。
// 同一个文件夹一次只能有一个在复制：开始时会清理上次中断留下的临时文件
enum import_result import_file(const char *from, const char *folder, const char *name, struct import_task *task,
                               import_progress progress, void *context);

#endif
