// FastRPC：在协处理器上调用一个函数。参数放在双方都能访问的内存里，消息只带这块内存的地址。
// 参数区的布局见 Linux 的 drivers/misc/fastrpc.c。反过来，协处理器要调用我们时，由我们的一次“取下一个请求”带回来，
// 编码见高通公开的 fastrpc 库（inc/listener_buf.h 和 idl/adsp_listener.idl）。在 tests/ 里有电脑上的测试
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { RPC_ARGUMENTS = 16, RPC_MESSAGE = 40, RPC_PAGE = 4096 };
enum { RPC_ROOT = 0, RPC_SENSORS = 2 };                             // 协处理器上的进程
enum { RPC_CONTROL = 0, RPC_PROCESS = 1, RPC_LISTENER = 3 };        // 固定的句柄：按名字打开模块、管理进程、反向调用
struct rpc_argument { uint8_t *data; uint32_t bytes; };

static inline uint32_t rpc_scalars(uint32_t method, uint32_t in, uint32_t out) { return method << 24 | in << 16 | out << 8; }
static inline uint32_t rpc_method(uint32_t scalars) { return scalars >> 24 & 31; }
static inline uint32_t rpc_inputs(uint32_t scalars) { return scalars >> 16 & 255; }
static inline uint32_t rpc_outputs(uint32_t scalars) { return scalars >> 8 & 255; }
static inline uint32_t rpc_handles(uint32_t scalars) { return scalars & 255; }

// 把参数排进共用内存，返回用掉的长度，放不下时返回 0。memory 按页对齐，bus 是协处理器看到的地址
size_t rpc_pack(uint8_t *memory, size_t room, uint64_t bus, uint32_t scalars, const struct rpc_argument *arguments);
// 调用结束后取出输出参数
void rpc_unpack(const uint8_t *memory, uint32_t scalars, const struct rpc_argument *arguments);
void rpc_message(uint8_t *out, uint32_t process, uint32_t thread, uint64_t context, uint32_t handle, uint32_t scalars, uint64_t bus, size_t bytes);
int rpc_reply(const uint8_t *data, size_t bytes, uint64_t *context, int32_t *result);

// 拆开协处理器发来的请求：输入指向 data，输出指向 answer 里留好的位置。返回应答的长度，格式不对时返回 -1
int rpc_nested(const uint8_t *data, size_t bytes, uint32_t scalars, struct rpc_argument *arguments, uint8_t *answer, size_t room);

#ifdef __cplusplus
}
#endif
