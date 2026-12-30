// FastRPC 的参数区、反向调用的编码、文件服务。协处理器一侧由这里的 call() 扮演，按公开的格式自己编码
#include "../DspWords.h"
#include "../RemoteCalls.h"
#include "check.h"

static void arguments(void) {
  _Alignas(4096) static uint8_t memory[3 * 4096];
  uint8_t in1[] = "abcd", in2[200], out1[300] = {0}, out2[1] = {0};
  memset(in2, 7, sizeof in2);
  const struct rpc_argument a[] = {{in1, 4}, {NULL, 0}, {in2, 200}, {out1, 300}, {out2, 1}};
  const uint32_t scalars = rpc_scalars(5, 3, 2);
  CHECK(scalars == 0x05030200 && rpc_method(scalars) == 5 && rpc_inputs(scalars) == 3 && rpc_outputs(scalars) == 2);
  memset(memory, 0xee, sizeof memory);
  const uint64_t bus = 0x110000000ull;
  const size_t used = rpc_pack(memory, sizeof memory, bus, scalars, a);
  // 5 * (16 + 8 + 16) + 384 = 584，对齐到 640
  CHECK(used == 640 + 128 + 256 + 384 + 1);
  CHECK(dsp_get64(memory) == bus + 640 && dsp_get64(memory + 8) == 4 && dsp_get64(memory + 24) == 0);
  CHECK(dsp_get32(memory + 80) == 1 && dsp_get32(memory + 88) == 0 && dsp_get32(memory + 80 + 4 * 8 + 4) == 4);
  CHECK(dsp_get64(memory + 120) == bus && dsp_get64(memory + 128) == 4096);
  CHECK(!memcmp(memory + 640, "abcd", 4) && memory[768] == 7 && memory[967] == 7 && !memory[968] && !memory[1024]);
  for (unsigned i = 200; i < 640; i++) CHECK(!memory[i]);
  memset(memory + 1024, 9, 300); memory[1408] = 5;
  rpc_unpack(memory, scalars, a);
  CHECK(out1[0] == 9 && out1[299] == 9 && out2[0] == 5 && in1[0] == 'a');
  static uint8_t wide[5000];
  const struct rpc_argument b[] = {{wide, 4000}, {wide, 5000}};
  CHECK(rpc_pack(memory, sizeof memory, bus, rpc_scalars(0, 2, 0), b));
  CHECK(dsp_get64(memory + 48 + 8) == 8192);                 // 跨页
  CHECK(!rpc_pack(memory, 8192, bus, rpc_scalars(0, 2, 0), b) && !rpc_pack(memory, 100, bus, scalars, a));
  uint8_t message[RPC_MESSAGE];
  rpc_message(message, 0, 7, 0x12, 1, scalars, bus, 4097);
  static const uint8_t expected[RPC_MESSAGE] = {0, 0, 0, 0, 7, 0, 0, 0, 0x12, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 2, 3, 5, 0, 0, 0, 0x10, 1, 0, 0, 0, 0, 0x20};
  CHECK(!memcmp(message, expected, RPC_MESSAGE));
  uint64_t context;
  int32_t result;
  const uint8_t reply[16] = {0x12, 0, 0, 0, 0, 0, 0, 0, 0xfe, 0xff, 0xff, 0xff};
  CHECK(rpc_reply(reply, 16, &context, &result) && context == 0x12 && result == -2 && !rpc_reply(reply, 11, &context, &result));
}

// ---- 协处理器一侧 ----

static struct dsp_files files;
static struct { char what[32], name[DSP_PATH]; int result; unsigned count, lines; char line[200]; uint64_t grown; } seen;
static void *resize(void *c, void *old, size_t before, size_t after) {
  (void)c;
  void *data = after ? malloc(after) : NULL;                 // 每次都换地方，容易发现用了旧指针
  if (data && old) memcpy(data, old, before < after ? before : after);
  if (data || !after) free(old);
  return data;
}
static void note(void *c, const char *what, const char *name, int result) { (void)c; snprintf(seen.what, sizeof seen.what, "%s", what); snprintf(seen.name, sizeof seen.name, "%s", name); seen.result = result; seen.count++; }
static void print(void *c, const char *line) { (void)c; seen.lines++; snprintf(seen.line, sizeof seen.line, "%s", line); }
static int grow(void *c, uint64_t bytes, uint64_t *address) { (void)c; seen.grown += bytes; *address = 0xc0000000; return 0; }
static struct remote_calls calls = {NULL, &files, grow, print, note};

static uint8_t answer[70000];
struct part { const void *data; uint32_t bytes; };
static uint8_t *outputs[4];
// 编码一次请求，交给 rpc_nested 和 remote_call，再检查应答的编码
static int call(uint32_t handle, uint32_t method, const struct part *in, unsigned ins, const uint32_t *out, unsigned outs) {
  uint8_t *data = aligned_alloc(16, 65536);
  size_t at = 0;
  for (unsigned i = 0; i < ins + outs; i++) {
    const uint32_t bytes = i < ins ? in[i].bytes : out[i - ins];
    dsp_put32(data + at, bytes); at += 4;
    if (i >= ins || !bytes) continue;
    at = (at + 7) & ~(size_t)7;
    memcpy(data + at, in[i].data, bytes); at += bytes;
  }
  struct rpc_argument a[RPC_ARGUMENTS];
  const uint32_t scalars = rpc_scalars(method > 31 ? 31 : method, ins, outs);
  uint8_t *exact = aligned_alloc(16, (at + 15) & ~(size_t)15);
  memcpy(exact, data, at);
  free(data);
  const int length = rpc_nested(exact, at, scalars, a, answer, sizeof answer);
  CHECK(length >= 0);
  const int result = remote_call(&calls, handle, scalars, a);
  size_t back = 0;
  for (unsigned i = 0; i < outs; i++) {
    CHECK(dsp_get32(answer + back) == out[i]);
    back += 4;
    if (!out[i]) continue;
    back = (back + 7) & ~(size_t)7;
    outputs[i] = answer + back;
    back += out[i];
  }
  CHECK(back == (size_t)length);
  free(exact);
  return result;
}
#define WORDS(...) (const uint32_t[]){__VA_ARGS__}
static uint32_t text(struct part *p, const char *s) { *p = (struct part){s, (uint32_t)strlen(s) + 1}; return p->bytes; }
static uint32_t module(const char *name) {
  struct part p[2];
  const uint32_t length = text(&p[1], name);
  p[0] = (struct part){WORDS(length, 64), 8};
  CHECK(call(0, 0, p, 2, WORDS(8, 64), 2) == 0);
  return dsp_get32(outputs[0] + 4) ? 0 : dsp_get32(outputs[0]);
}
static uint32_t std;
static int openPath(const char *path, const char *mode, uint32_t *fd) {
  struct part p[5];
  const uint32_t a = text(&p[1], "ADSP_LIBRARY_PATH"), b = text(&p[2], ";"), c = text(&p[3], path), d = text(&p[4], mode);
  p[0] = (struct part){WORDS(a, b, c, d), 16};
  const int result = call(std, 19, p, 5, WORDS(4), 1);
  *fd = dsp_get32(outputs[0]);
  return result;
}
static int withPath(uint32_t method, const char *path, const uint32_t *out, unsigned outs) {
  struct part p[2];
  const uint32_t length = text(&p[1], path);
  const uint32_t plain[] = {length, 0}, extended[] = {method, length};
  p[0] = method >= 31 ? (struct part){extended, 8} : (struct part){plain, method == 29 ? 8 : 4};
  return call(std, method, p, 2, out, outs);
}
static int withFile(uint32_t method, uint32_t fd, uint32_t b, uint32_t c, const uint32_t *out, unsigned outs) {
  return call(std, method, (const struct part[]){{WORDS(fd, b, c), 12}}, 1, out, outs);
}
static int writeText(uint32_t fd, const char *s, uint32_t bytes) {
  return call(std, 5, (const struct part[]){{WORDS(fd, bytes), 8}, {s, bytes}}, 2, WORDS(8), 1);
}
static int renameTo(const char *from, const char *to) {
  struct part p[3];
  const uint32_t a = text(&p[1], from), b = text(&p[2], to);
  p[0] = (struct part){WORDS(33, a, b), 12};
  return call(std, 33, p, 3, NULL, 0);
}

static size_t pack(uint8_t *to, const char *path, const char *data) {
  const uint32_t a = (uint32_t)strlen(path), b = (uint32_t)strlen(data);
  memset(to, 0, 8 + a + b + 8);
  dsp_put32(to, a); dsp_put32(to + 4, b);
  memcpy(to + 8, path, a);
  memcpy(to + 8 + ((a + 3) & ~3u), data, b);
  return 8 + ((a + 3) & ~3u) + ((b + 3) & ~3u);
}
static void service(void) {
  static uint8_t archive[1024];
  files = (struct dsp_files){.resize = resize, .note = note};
  size_t bytes = pack(archive, "/vendor/etc/sensors/sns_reg_config", "version=1\nfile=x\n");
  bytes += pack(archive + bytes, "/vendor/etc/sensors/config/a.json", "{\"a\":1}");
  bytes += pack(archive + bytes, "/vendor/etc/sensors/config/b.json", "{}");
  bytes += pack(archive + bytes, "/sys/devices/soc0/soc_id", "356\n");
  CHECK(dsp_files_load(&files, archive, bytes) == 4 && dsp_files_load(&files, archive, bytes - 5) == -1);
  CHECK(dsp_files_add(&files, "/mnt/vendor/persist/sensors/registry/registry", NULL, 0));

  uint32_t fd, other;
  CHECK(!module("libother.so") && seen.result == -5);
  std = module("apps_std");
  CHECK(std && !seen.result);
  // 读
  CHECK(openPath("/vendor/etc/sensors//sns_reg_config", "r", &fd) == 0 && fd);
  CHECK(withFile(4, fd, 10, 0, WORDS(8, 10), 2) == 0 && dsp_get32(outputs[0]) == 10 && !dsp_get32(outputs[0] + 4) && !memcmp(outputs[1], "version=1\n", 10));
  CHECK(withFile(8, fd, 0, 0, WORDS(4), 1) == 0 && dsp_get32(outputs[0]) == 10);
  CHECK(withFile(4, fd, 10, 0, WORDS(8, 10), 2) == 0 && dsp_get32(outputs[0]) == 7 && dsp_get32(outputs[0] + 4) == 1);
  CHECK(withFile(9, fd, 0, 0, NULL, 0) == 0 && withFile(20, fd, 32, 0, WORDS(4, 32), 2) == 0 && !strcmp((char *)outputs[1], "version=1\n"));
  CHECK(withFile(9, fd, (uint32_t)-7, 2, NULL, 0) == 0 && withFile(4, fd, 4, 0, WORDS(8, 4), 2) == 0 && !memcmp(outputs[1], "file", 4));
  CHECK(withFile(10, fd, 0, 0, WORDS(8), 1) == 0 && dsp_get64(outputs[0]) == 17);
  CHECK(writeText(fd, "x", 1) == 9);
  CHECK(withFile(3, fd, 0, 0, NULL, 0) == 0 && withFile(3, fd, 0, 0, NULL, 0) == 9);
  CHECK(openPath("/vendor/etc/sensors/none", "r", &fd) == 2 && !fd && openPath("oemconfig.so", "r", &fd) == 2);
  CHECK(openPath("/sys/devices/soc0/soc_id", "w", &fd) == 13);
  CHECK(openPath("/vendor/etc/sensors/config", "r", &fd) == 21);
  // 目录
  CHECK(withPath(26, "/vendor/etc/sensors/config/", WORDS(8), 1) == 0);
  const uint64_t folder = dsp_get64(outputs[0]);
  unsigned names = 0;
  for (;;) {
    CHECK(call(std, 28, (const struct part[]){{&folder, 8}}, 1, WORDS(264), 1) == 0);
    if (dsp_get32(outputs[0] + 260)) break;
    CHECK(!strcmp((char *)outputs[0] + 4, names ? "b.json" : "a.json"));
    names++;
  }
  CHECK(names == 2 && call(std, 27, (const struct part[]){{&folder, 8}}, 1, NULL, 0) == 0);
  CHECK(withPath(26, "/vendor/etc/sensors", WORDS(8), 1) == 0);
  const uint64_t parent = dsp_get64(outputs[0]);
  for (names = 0;; names++) {
    CHECK(call(std, 28, (const struct part[]){{&parent, 8}}, 1, WORDS(264), 1) == 0);
    if (dsp_get32(outputs[0] + 260)) break;
  }
  CHECK(names == 2 && call(std, 27, (const struct part[]){{&parent, 8}}, 1, NULL, 0) == 0);   // sns_reg_config 和 config
  CHECK(withPath(26, "/vendor/none", WORDS(8), 1) == 2);
  // 状态
  CHECK(withPath(31, "/vendor/etc/sensors/config/a.json", WORDS(96), 1) == 0 && dsp_get32(outputs[0] + 24) == 0100644 && dsp_get64(outputs[0] + 40) == 7);
  CHECK(withPath(31, "/mnt/vendor/persist/sensors", WORDS(96), 1) == 0 && dsp_get32(outputs[0] + 24) == 040755);
  CHECK(withPath(31, "/mnt/none", WORDS(96), 1) == 2 && withPath(22, "/mnt/none", WORDS(1), 1) == 0 && !outputs[0][0]);
  CHECK(withPath(22, "/sys/devices/soc0/soc_id", WORDS(1), 1) == 0 && outputs[0][0] == 1);
  // 写到临时文件，再改名盖掉旧的，固件写登记表就是这样
#define REGISTRY "/mnt/vendor/persist/sensors/registry/registry/"
  static char long1[14000];
  memset(long1, 'q', sizeof long1);
  CHECK(openPath(REGISTRY "list.csv", "w", &fd) == 0 && writeText(fd, "old", 3) == 0 && dsp_get32(outputs[0]) == 3 && withFile(3, fd, 0, 0, NULL, 0) == 0);
  CHECK(openPath(REGISTRY "temp", "w+", &fd) == 0 && writeText(fd, long1, sizeof long1) == 0 && writeText(fd, "end", 3) == 0);
  CHECK(withFile(9, fd, 13999, 0, NULL, 0) == 0 && withFile(4, fd, 8, 0, WORDS(8, 8), 2) == 0 && dsp_get32(outputs[0]) == 4 && !memcmp(outputs[1], "qend", 4));
  CHECK(withPath(24, REGISTRY "temp", NULL, 0) == 16);        // 还开着
  CHECK(withFile(3, fd, 0, 0, NULL, 0) == 0 && renameTo(REGISTRY "temp", REGISTRY "list.csv") == 0);
  CHECK(!dsp_files_find(&files, REGISTRY "temp") && dsp_files_find(&files, REGISTRY "list.csv")->size == 14003);
  CHECK(openPath(REGISTRY "list.csv", "a", &fd) == 0 && writeText(fd, "!", 1) == 0 && withFile(4, fd, 1, 0, WORDS(8, 1), 2) == 9 && withFile(3, fd, 0, 0, NULL, 0) == 0);
  CHECK(dsp_files_find(&files, REGISTRY "list.csv")->size == 14004);
  CHECK(openPath(REGISTRY "list.csv", "r+", &fd) == 0 && withFile(32, 32, fd, 5, NULL, 0) == 0 && dsp_files_find(&files, REGISTRY "list.csv")->size == 5 && withFile(3, fd, 0, 0, NULL, 0) == 0);
  // 固件用 .. 写到上一级
  CHECK(openPath(REGISTRY "../sns_reg_version", "w", &fd) == 0 && withFile(3, fd, 0, 0, NULL, 0) == 0);
  CHECK(dsp_files_find(&files, "/mnt/vendor/persist/sensors/registry/sns_reg_version") && withPath(24, "/../mnt/./vendor/persist/sensors/registry/registry/../sns_reg_version/", NULL, 0) == 0);
  CHECK(withPath(31, "/..", WORDS(96), 1) == 0);
  // 建立和删除目录
  CHECK(withPath(29, REGISTRY "new", NULL, 0) == 0 && withPath(29, REGISTRY "new", NULL, 0) == 17);
  CHECK(openPath(REGISTRY "new/x", "w", &fd) == 0 && withFile(3, fd, 0, 0, NULL, 0) == 0 && withPath(30, REGISTRY "new", NULL, 0) == 39);
  CHECK(withPath(24, REGISTRY "new/x", NULL, 0) == 0 && withPath(30, REGISTRY "new", NULL, 0) == 0 && withPath(31, REGISTRY "new", WORDS(96), 1) == 2);
  CHECK(withPath(16, "ADSP_LIBRARY_PATH", WORDS(4), 1) == 2);
  // 打开太多
  uint32_t handles[DSP_OPEN];
  for (int i = 0; i < DSP_OPEN; i++) CHECK(openPath("/sys/devices/soc0/soc_id", "r", &handles[i]) == 0);
  CHECK(openPath("/sys/devices/soc0/soc_id", "r", &other) == 24);
  for (int i = 0; i < DSP_OPEN; i++) CHECK(withFile(3, handles[i], 0, 0, NULL, 0) == 0);
  // 进程没有关掉文件就不在了，重新启动以后又能全部打开，文件内容不变
  for (int i = 0; i < DSP_OPEN; i++) CHECK(openPath("/sys/devices/soc0/soc_id", "r", &handles[i]) == 0);
  dsp_files_close(&files);
  CHECK(withFile(3, handles[0], 0, 0, NULL, 0) == 9);
  for (int i = 0; i < DSP_OPEN; i++) CHECK(openPath("/sys/devices/soc0/soc_id", "r", &handles[i]) == 0);
  dsp_files_close(&files);
  CHECK(dsp_files_find(&files, REGISTRY "list.csv"));
  // 内存和日志
  const uint32_t mem = module("apps_mem"), log = module("adspmsgd_apps");
  uint8_t request[32] = {0};
  dsp_put32(request + 8, 0x1000); dsp_put64(request + 24, 0x40000);
  CHECK(call(mem, 2, (const struct part[]){{request, 32}}, 1, WORDS(16), 1) == 0 && seen.grown == 0x40000 && dsp_get64(outputs[0] + 8) == 0xc0000000);
  dsp_put32(request + 8, 8);
  CHECK(call(mem, 2, (const struct part[]){{request, 32}}, 1, WORDS(16), 1) == 20);
  CHECK(call(log, 0, (const struct part[]){{WORDS(12), 4}, {"one\ntwo\n\1hi", 12}}, 2, NULL, 0) == 0 && seen.lines == 3 && !strcmp(seen.line, "hi"));
  CHECK(call(0x99, 0, (const struct part[]){{WORDS(0), 4}}, 1, NULL, 0) == 20 && call(std, 6, (const struct part[]){{WORDS(1, 8), 8}}, 1, WORDS(4, 8), 2) == 20);
  // 乱改的请求不越界
  srand(2);
  for (int i = 0; i < 60000; i++) {
    uint8_t noise[96];
    for (unsigned k = 0; k < sizeof noise; k++) noise[k] = rand() % 3 ? 0 : (uint8_t)(rand() % 40);
    const size_t size = 1 + (size_t)rand() % sizeof noise;
    uint8_t *exact = aligned_alloc(16, (size + 15) & ~(size_t)15);
    memcpy(exact, noise, size);
    struct rpc_argument a[RPC_ARGUMENTS];
    const uint32_t scalars = rpc_scalars((uint32_t)rand() % 32, (uint32_t)rand() % 5, (uint32_t)rand() % 3);
    if (rpc_nested(exact, size, scalars, a, answer, 4096) >= 0) remote_call(&calls, rand() % 5 ? std : mem, scalars, a);
    free(exact);
  }
  for (uint32_t i = 0; i < files.count; i++) free(files.files[i].data);
}

int main(void) { arguments(); service(); PASS("calls"); }
