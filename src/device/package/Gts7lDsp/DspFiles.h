// 传感器处理器的文件服务。它的固件从 /vendor/etc/sensors 读配置，把整理好的登记表写到 /mnt/vendor/persist/sensors/registry。
// 这里全部放在内存里：配置是编进内核的只读文件，写入的内容重启后消失，由固件重新生成。不读也不写平板的 persist 分区。
// 函数编号和参数见高通公开的 fastrpc 库 idl/apps_std.idl。在 tests/ 里有电脑上的测试
#pragma once
#include "FastRpc.h"
#ifdef __cplusplus
extern "C" {
#endif

enum { DSP_FILES = 1024, DSP_OPEN = 48, DSP_PATH = 160, DSP_FILE_MOST = 4 << 20 };
struct dsp_file { char path[DSP_PATH]; const uint8_t *fixed; uint8_t *data; uint32_t size, room; uint8_t used, folder; };
struct dsp_open_file { uint8_t used, folder, readable, writable, append; uint32_t file, at; };
struct dsp_files {
  void *context;
  void *(*resize)(void *context, void *old, size_t before, size_t after);              // 失败时返回 NULL，原来的不变
  void (*note)(void *context, const char *what, const char *path, int result);         // 供日志使用
  uint32_t count, written;
  struct dsp_file files[DSP_FILES];
  struct dsp_open_file open[DSP_OPEN];
};
int dsp_files_add(struct dsp_files *f, const char *path, const uint8_t *data, uint32_t bytes);   // data 要一直存在；为 NULL 时建立目录
// 编译脚本生成的文件包：每项是路径长度、文件长度、路径、内容，各自补齐到 4 字节。返回文件数，格式不对时返回 -1
int dsp_files_load(struct dsp_files *f, const uint8_t *archive, size_t bytes);
// 处理一次 apps_std 调用，返回值就是给协处理器的结果
int dsp_files_call(struct dsp_files *f, uint32_t scalars, const struct rpc_argument *arguments);
void dsp_files_close(struct dsp_files *f);                                                       // 使用者已经不在了，它打开的都关掉
const struct dsp_file *dsp_files_find(const struct dsp_files *f, const char *path);

#ifdef __cplusplus
}
#endif
