/* SPDX-License-Identifier: MIT */
#include "RemoteCalls.h"
#include "DspWords.h"

enum { Files = 0x10, Memory = 0x11, Messages = 0x12, Unsupported = 20, addPages = 0x1000 };

static int contains(const struct rpc_argument *text, const char *word) {
  uint32_t length = 0;
  while (word[length]) length++;
  for (uint32_t at = 0; at + length <= text->bytes; at++) {
    uint32_t n = 0;
    while (n < length && text->data[at + n] == (uint8_t)word[n]) n++;
    if (n == length) return 1;
  }
  return 0;
}

static int control(struct remote_calls *r, uint32_t scalars, const struct rpc_argument *a) {
  const uint32_t in = rpc_inputs(scalars), out = rpc_outputs(scalars), method = rpc_method(scalars);
  if (method == 0) {
    if (in < 2 || !out || a[in].bytes < 8 || !a[1].bytes || a[1].data[a[1].bytes - 1]) return Unsupported;
    const uint32_t handle = contains(&a[1], "apps_std") ? Files : contains(&a[1], "apps_mem") ? Memory : contains(&a[1], "adspmsgd_apps") ? Messages : 0;
    r->note(r->context, "module", (const char *)a[1].data, handle ? 0 : -5);
    dsp_put32(a[in].data, handle);
    dsp_put32(a[in].data + 4, handle ? 0 : (uint32_t)-5);
    return 0;
  }
  if (method != 1 || !out || a[in].bytes < 4) return Unsupported;
  dsp_put32(a[in].data, 0);
  return 0;
}
static int memory(struct remote_calls *r, uint32_t scalars, const struct rpc_argument *a) {
  const uint32_t in = rpc_inputs(scalars), out = rpc_outputs(scalars), method = rpc_method(scalars);
  const int wide = method == 2;
  if ((method != 0 && !wide) || !in || !out || a[0].bytes < (wide ? 32u : 20u) || a[in].bytes < (wide ? 16u : 8u)) {
    r->note(r->context, "apps_mem call", "", (int)method);
    return Unsupported;
  }
  const uint32_t flags = dsp_get32(a[0].data + 8);
  const uint64_t bytes = wide ? dsp_get64(a[0].data + 24) : dsp_get32(a[0].data + 16);
  uint64_t address = 0;
  const int result = flags == addPages ? r->grow(r->context, bytes, &address) : Unsupported;
  r->note(r->context, "more memory", flags == addPages ? "heap" : "other kind", result);
  if (result) return result;
  /* 前一个是我们这边的地址，它只用来还给我们 */
  if (wide) { dsp_put64(a[in].data, address); dsp_put64(a[in].data + 8, address); }
  else { dsp_put32(a[in].data, (uint32_t)address); dsp_put32(a[in].data + 4, (uint32_t)address); }
  return 0;
}
static int message(struct remote_calls *r, uint32_t scalars, const struct rpc_argument *a) {
  if (rpc_method(scalars) || rpc_inputs(scalars) < 2) return Unsupported;
  char line[160];
  uint32_t n = 0;
  for (uint32_t i = 0; i <= a[1].bytes; i++) {
    const uint8_t c = i < a[1].bytes ? a[1].data[i] : 0;
    if (c >= 32 && c < 127) line[n++] = (char)c;
    if (n && (n == sizeof line - 1 || c == '\n' || !c)) { line[n] = 0; r->print(r->context, line); n = 0; }
  }
  return 0;
}

int remote_call(struct remote_calls *r, uint32_t handle, uint32_t scalars, const struct rpc_argument *a) {
  switch (handle) {
    case RPC_CONTROL: return control(r, scalars, a);
    case Files: return dsp_files_call(r->files, scalars, a);
    case Memory: return memory(r, scalars, a);
    case Messages: return message(r, scalars, a);
    default: r->note(r->context, "unknown handle", "", (int)handle); return Unsupported;
  }
}

void remote_open_arguments(struct rpc_argument *a, uint8_t *words, char *name, uint8_t *error) {
  uint32_t length = 0;
  while (name[length]) length++;
  dsp_put32(words, length + 1);
  dsp_put32(words + 4, REMOTE_ERROR);
  a[0] = (struct rpc_argument){words, 8};
  a[1] = (struct rpc_argument){(uint8_t *)name, length + 1};
  a[2] = (struct rpc_argument){words + 8, 8};
  a[3] = (struct rpc_argument){error, REMOTE_ERROR};
}
