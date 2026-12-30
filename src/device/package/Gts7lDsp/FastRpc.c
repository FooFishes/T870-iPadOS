/* SPDX-License-Identifier: MIT */
#include "FastRpc.h"
#include "DspWords.h"

/* 参数区：每个参数的 {地址, 长度}，每个参数的 {有没有, 第几页}，每个参数的 {页地址, 长度}，
 * 然后是 16 个文件编号和 64 个校验值（都不用，填零），最后是按 128 字节对齐的内容 */
enum { bufferEntry = 16, listEntry = 8, pageEntry = 16, extra = 16 * 8 + 64 * 4, align = 128 };

static size_t up(size_t value, size_t to) { return (value + to - 1) & ~(to - 1); }

size_t rpc_pack(uint8_t *memory, size_t room, uint64_t bus, uint32_t scalars, const struct rpc_argument *arguments) {
  const uint32_t in = rpc_inputs(scalars), count = in + rpc_outputs(scalars);
  const size_t lists = bufferEntry * (size_t)count, pages = lists + listEntry * (size_t)count, head = pages + pageEntry * (size_t)count + extra;
  size_t at = up(head, align);
  if (count > RPC_ARGUMENTS || rpc_handles(scalars) || at > room) return 0;
  for (size_t i = 0; i < at; i++) memory[i] = 0;
  for (uint32_t i = 0; i < count; i++) {
    const uint32_t bytes = arguments[i].bytes;
    dsp_put64(memory + bufferEntry * i + 8, bytes);
    dsp_put32(memory + lists + listEntry * i, bytes != 0);
    dsp_put32(memory + lists + listEntry * i + 4, i);
    if (!bytes) continue;
    for (; at & (align - 1) && at < room; at++) memory[at] = 0;
    if (bytes > room - at) return 0;
    /* 地址只用到页内的偏移，其余由页地址决定 */
    dsp_put64(memory + bufferEntry * i, bus + at);
    const uint64_t first = (bus + at) & ~(uint64_t)(RPC_PAGE - 1), last = (bus + at + bytes - 1) & ~(uint64_t)(RPC_PAGE - 1);
    dsp_put64(memory + pages + pageEntry * i, first);
    dsp_put64(memory + pages + pageEntry * i + 8, last - first + RPC_PAGE);
    for (uint32_t b = 0; b < bytes; b++) memory[at + b] = i < in ? arguments[i].data[b] : 0;
    at += bytes;
  }
  return at;
}
void rpc_unpack(const uint8_t *memory, uint32_t scalars, const struct rpc_argument *arguments) {
  const uint32_t in = rpc_inputs(scalars), count = in + rpc_outputs(scalars);
  size_t at = up((bufferEntry + listEntry + pageEntry) * (size_t)count + extra, align);
  for (uint32_t i = 0; i < count; i++) {
    if (!arguments[i].bytes) continue;
    at = up(at, align);
    for (uint32_t b = 0; i >= in && b < arguments[i].bytes; b++) arguments[i].data[b] = memory[at + b];
    at += arguments[i].bytes;
  }
}
void rpc_message(uint8_t *out, uint32_t process, uint32_t thread, uint64_t context, uint32_t handle, uint32_t scalars, uint64_t bus, size_t bytes) {
  dsp_put32(out, process);
  dsp_put32(out + 4, thread);
  dsp_put64(out + 8, context);
  dsp_put32(out + 16, handle);
  dsp_put32(out + 20, scalars);
  dsp_put64(out + 24, bus);
  dsp_put64(out + 32, up(bytes, RPC_PAGE));
}
int rpc_reply(const uint8_t *data, size_t bytes, uint64_t *context, int32_t *result) {
  if (bytes < 12) return 0;
  *context = dsp_get64(data);
  *result = (int32_t)dsp_get32(data + 8);
  return 1;
}

int rpc_nested(const uint8_t *data, size_t bytes, uint32_t scalars, struct rpc_argument *arguments, uint8_t *answer, size_t room) {
  const uint32_t in = rpc_inputs(scalars), out = rpc_outputs(scalars);
  size_t at = 0, end = 0;
  if (in + out > RPC_ARGUMENTS || rpc_handles(scalars)) return -1;
  for (uint32_t i = 0; i < in + out; i++) {
    if (at + 4 > bytes) return -1;
    const uint32_t length = dsp_get32(data + at);
    at += 4;
    arguments[i] = (struct rpc_argument){NULL, length};
    if (i < in) {
      if (!length) continue;
      at = up(at, 8);
      if (at > bytes || length > bytes - at) return -1;
      arguments[i].data = (uint8_t *)(uintptr_t)(data + at);      /* 只读 */
      at += length;
      continue;
    }
    if (end + 4 > room) return -1;
    dsp_put32(answer + end, length);
    end += 4;
    if (!length) continue;
    for (; end & 7 && end < room; end++) answer[end] = 0;
    if (end > room || length > room - end) return -1;
    arguments[i].data = answer + end;
    for (uint32_t b = 0; b < length; b++) answer[end + b] = 0;
    end += length;
  }
  return (int)end;
}
