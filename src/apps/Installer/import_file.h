// 把一个文件放进文件夹，不损坏原来的同名文件。纯 C，设备上和主机测试共用。
#ifndef IMPORT_FILE_H
#define IMPORT_FILE_H
#include <stdbool.h>
#include <stdint.h>

enum import_result {
    IMPORT_OK = 0,
    IMPORT_BAD_NAME,    // 文件名不能用
    IMPORT_SOURCE,      // 来源读不出，或者读到的长度不对
    IMPORT_SPACE,       // 空间不足
    IMPORT_WRITE,       // 其他写入错误
    IMPORT_MISMATCH,    // 写完读回与来源不同
    IMPORT_CANCELLED,
};

// 每复制一段调用一次，返回 false 就取消
typedef bool (*import_progress)(void *context, uint64_t done, uint64_t total);

// 先写到同一文件夹里的临时文件，读回核对，再改名成 name。没有返回 IMPORT_OK 时，原来的同名文件一定不变，也不留下临时文件。
// 来源就是那个文件本身时什么也不做。同一个文件夹一次只能有一个在复制：开始时会清理上次中断留下的临时文件
enum import_result import_file(const char *from, const char *folder, const char *name, import_progress progress, void *context);

#endif
