// 协处理器反过来调用我们的函数。它先按名字打开模块（remotectl），再用得到的句柄调用。
// 提供三个模块：apps_std（文件，见 DspFiles.h）、apps_mem（要更多内存）、adspmsgd_apps（打印日志）。
// 编号和参数见高通公开的 fastrpc 库的 idl 目录。在 tests/ 里有电脑上的测试
#pragma once
#include "DspFiles.h"
#ifdef __cplusplus
extern "C" {
#endif

struct remote_calls {
  void *context;
  struct dsp_files *files;
  int (*grow)(void *context, uint64_t bytes, uint64_t *address);    // 给它的堆增加内存，得到它自己的地址。返回 0 表示成功
  void (*print)(void *context, const char *line);
  void (*note)(void *context, const char *what, const char *name, int result);
};
int remote_call(struct remote_calls *r, uint32_t handle, uint32_t scalars, const struct rpc_argument *arguments);

// 我们调用协处理器时用到的参数
enum { REMOTE_NAME = 64, REMOTE_ERROR = 64 };
// 打开协处理器上的模块：arguments 有 4 个，对应 rpc_scalars(0, 2, 2)。words 至少 4 个字
void remote_open_arguments(struct rpc_argument *arguments, uint8_t *words, char *name, uint8_t *error);

#ifdef __cplusplus
}
#endif
