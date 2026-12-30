#ifndef GTS7L_KERNEL_FILE_H
#define GTS7L_KERNEL_FILE_H
#include <stddef.h>
#include <sys/types.h>

// 从 at 开始写，at 为 0 时先清空文件。写完、落盘并关闭都成功才返回 0。
// 打不开时返回负的错误号，文件没有动过，多半是数据卷还没有挂载；其余错误返回正数，这时文件内容不可靠
extern "C" int gts7l_file_write (const char *path, const void *bytes, size_t length, off_t at);
#endif
