// 换掉一个文件的内容：先在同一个文件夹里写一份新的，读回来核对，再改名替换。任何一步失败或者中途断电，原来的文件都不变。
// 直接改写原来的文件不行：写到一半失败时，新旧内容混在一起；而且内核里的 vnode_open 不理会 O_TRUNC（vfs_vnops.c），新内容较短时后面会残留旧的
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

struct wanted_file { const char *path; const uint8_t *data; size_t size; uint16_t mode; uint32_t user; };    // user 同时用作组
// 每一步返回 0 或错误码
struct file_steps {
  void *context;
  int (*same)(void *context, const char *path, const struct wanted_file *f);           // 内容不同时返回 FILE_DIFFERENT
  int (*write)(void *context, const char *path, const struct wanted_file *f);          // 建立或清空，写入全部内容、所有者和权限，并落盘
  int (*rename)(void *context, const char *from, const char *to);                      // 替换已有的
  int (*remove)(void *context, const char *path);
};
enum { FILE_DIFFERENT = -2, FILE_REPLACED = -1, FILE_UNCHANGED = 0, FILE_PATH = 256 };
// 返回 FILE_UNCHANGED（本来就相同）、FILE_REPLACED 或错误码。返回错误码时原来的文件没有动过
int file_replace(const struct file_steps *steps, const struct wanted_file *f);
// 只核对，不改动：0、FILE_DIFFERENT 或错误码。读不出来时先等一等（pause）再试，一共最多 tries 次
int file_check(const struct file_steps *steps, const struct wanted_file *f, unsigned tries, void (*pause)(void));
#ifdef __cplusplus
}
#endif
