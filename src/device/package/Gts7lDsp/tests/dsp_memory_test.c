// 固件装载计划、公共内存、状态位和 AOP 邮箱。参数是可选的真实 .mdt 文件，后面跟保留内存的大小
#include "../AopMail.h"
#include "../DspImage.h"
#include "../DspWords.h"
#include "../SharedMemory.h"
#include "../Smp2p.h"
#include "check.h"

// ---- 固件 ----

static void entry(uint8_t *mdt, unsigned i, uint32_t type, uint32_t address, uint32_t file, uint32_t room, uint32_t flags) {
  uint8_t *p = mdt + 52 + 32 * i;
  dsp_put32(p, type); dsp_put32(p + 12, address); dsp_put32(p + 16, file); dsp_put32(p + 20, room); dsp_put32(p + 24, flags);
}
static size_t header(uint8_t *mdt, unsigned entries) {
  memset(mdt, 0, 1024);
  memcpy(mdt, "\177ELF\1\1", 6);
  dsp_put32(mdt + 28, 52); dsp_put16(mdt + 42, 32); dsp_put16(mdt + 44, entries);
  return 52 + 32 * entries;
}
static void images(void) {
  uint8_t mdt[1024];
  struct dsp_image image;
  size_t bytes = header(mdt, 5);
  entry(mdt, 0, 0, 0, 212, 0, 7u << 24);
  entry(mdt, 1, 0, 0, 300, 0, 2u << 24);
  entry(mdt, 2, 1, 0x88101000, 0x500, 0x1234, 1u << 27);
  entry(mdt, 3, 1, 0x88000000, 0x1000, 0x1000, 1u << 27);
  entry(mdt, 4, 1, 0x88101234, 0, 0x100, 1u << 27);
  CHECK(!dsp_image_plan(mdt, bytes, 0x110000, &image));           // 第 4 段和第 2 段重叠
  entry(mdt, 4, 1, 0x88102240, 0, 0x100, 1u << 27);
  CHECK(dsp_image_plan(mdt, bytes, 0x110000, &image));
  CHECK(image.count == 3 && image.relocatable && image.extent == 0x103000);
  CHECK(image.segments[0].file == 3 && image.segments[0].offset == 0);
  CHECK(image.segments[1].file == 2 && image.segments[1].offset == 0x101000 && image.segments[1].bytes == 0x500 && image.segments[1].room == 0x1234);
  CHECK(image.segments[2].file == 4 && image.segments[2].bytes == 0);
  CHECK(!dsp_image_plan(mdt, bytes, 0x102fff, &image));           // 放不下
  CHECK(!dsp_image_plan(mdt, bytes - 1, 0x110000, &image));       // 文件头不全
  entry(mdt, 3, 1, 0x88000000, 0x1001, 0x1000, 1u << 27);
  CHECK(!dsp_image_plan(mdt, bytes, 0x110000, &image));           // 文件比占用的长
  entry(mdt, 3, 1, 0xfffff000, 0x1000, 0xffffffff, 1u << 27);
  CHECK(!dsp_image_plan(mdt, bytes, 0x110000, &image));
  const uint8_t archive[] = {2, 0, 0, 0, 255, 0, 0, 0, 28, 0, 0, 0, 3, 0, 0, 0, 2, 0, 0, 0, 31, 0, 0, 0, 2, 0, 0, 0, 'm', 'd', 't', 'x', 'y'};
  uint32_t size;
  CHECK(!memcmp(dsp_image_file(archive, sizeof archive, DSP_HEADER, &size), "mdt", 3) && size == 3);
  CHECK(!memcmp(dsp_image_file(archive, sizeof archive, 2, &size), "xy", 2) && size == 2 && !dsp_image_file(archive, sizeof archive, 3, &size));
  CHECK(!dsp_image_file(archive, sizeof archive - 1, 2, &size) && !dsp_image_file(archive, 0, 2, &size) && !dsp_image_file(archive, 20, 2, &size));
  entry(mdt, 1, 1, 0x88000000, 300, 300, 0);
  CHECK(!dsp_image_plan(mdt, bytes, 0x110000, &image));           // 没有签名
}
static void realImage(const char *path, uint32_t region) {
  static uint8_t mdt[65536];
  FILE *f = fopen(path, "rb");
  CHECK(f);
  const size_t bytes = fread(mdt, 1, sizeof mdt, f);
  fclose(f);
  struct dsp_image image;
  CHECK(dsp_image_plan(mdt, bytes, region, &image));
  uint32_t files = 0;
  for (unsigned i = 0; i < image.count; i++) {
    char name[512];
    snprintf(name, sizeof name, "%.*s.b%02u", (int)strlen(path) - 4, path, image.segments[i].file);
    f = fopen(name, "rb");
    if (!image.segments[i].bytes) { if (f) fclose(f); continue; }
    CHECK(f);
    fseek(f, 0, SEEK_END);
    CHECK((uint32_t)ftell(f) == image.segments[i].bytes);
    fclose(f);
    files += image.segments[i].bytes;
  }
  printf("%s: %u segments, %u bytes of files, %x of %x bytes, relocatable %u\n", strrchr(path, '/') + 1, image.count, files, image.extent, region, image.relocatable);
}

// ---- 公共内存 ----

enum { total = 0x20000, privateAt = 0x2000, privateSize = 0x4000, publicAt = 0x8000, publicSize = 0x4000 };
static uint32_t memory[total / 4];
static void word(uint32_t at, uint32_t value) { memory[at / 4] = value; }
static void place(uint32_t at, uint32_t size, uint32_t hosts) {
  word(at, 0x54525024); word(at + 4, hosts); word(at + 8, size); word(at + 12, 32); word(at + 16, size);
}
static void build(uint32_t version) {
  memset(memory, 0, sizeof memory);
  word(92, version << 16); word(192, 1);
  const uint32_t table = total - 4096;
  word(table, 0x434f5424); word(table + 4, 1); word(table + 8, 2);
  word(table + 32, privateAt); word(table + 36, privateSize); word(table + 44, 0 | 3 << 16); word(table + 48, 32);
  word(table + 80, publicAt); word(table + 84, publicSize); word(table + 92, 0xfffefffe); word(table + 96, 32);
  word(table + 128, 0x49494953); word(table + 144, 600);
  place(privateAt, privateSize, 3u << 16);
  place(publicAt, publicSize, 0xfffefffe);
}
static void sharedMemory(void) {
  struct smem s;
  uint32_t at, size, other;
  build(12);
  CHECK(smem_open(&s, memory, total) == 0 && s.items == 600 && s.version == 12);
  CHECK(!smem_find(&s, 3, 481, &at, &size));
  CHECK(smem_allocate(&s, 3, 481, 341, &at) == 1 && at == privateAt + 32 + 16 && !(at & 7));
  CHECK(smem_find(&s, 3, 481, &other, &size) && other == at && size == 341);
  CHECK(smem_allocate(&s, 3, 481, 341, &other) == 2 && other == at);
  CHECK(smem_allocate(&s, 3, 481, 342, &other) == -3);                       // 已经存在，但太小
  CHECK(smem_allocate(&s, 3, 478, 32, &at) == 1 && at == other + 344 + 16);
  CHECK(smem_find(&s, 3, 478, &other, &size) && other == at && size == 32);
  CHECK(smem_find(&s, 3, 481, &other, &size) && size == 341);
  CHECK(smem_allocate(&s, 3, 479, privateSize, &at) == -4);
  CHECK(smem_allocate(&s, 3, 600, 8, &at) == -1 && smem_allocate(&s, 3, 7, 8, &at) == -1);
  CHECK(smem_allocate(&s, 2, 443, 340, &at) == -2);
  // 对方放在末尾、可以缓存的一项：说明占 32 字节，数据在它前面
  const uint32_t end = privateAt + privateSize;
  word(end - 32, 0xa5a5 | 430u << 16); word(end - 28, 64); word(end - 24, 4);
  word(privateAt + 16, privateSize - 96);
  CHECK(smem_find(&s, 3, 430, &at, &size) && at == end - 96 && size == 60);
  // 公共部分
  word(publicAt + 32, 0xa5a5 | 137u << 16); word(publicAt + 36, 16); word(publicAt + 40, 8u << 16); word(publicAt + 12, 72);
  CHECK(smem_find(&s, SMEM_GLOBAL, 137, &at, &size) && at == publicAt + 32 + 16 + 8 && size == 16);
  CHECK(smem_find(&s, 5, 137, &at, &size));                                  // 没有自己的分区时用公共部分
  CHECK(!smem_find(&s, 3, 137, &at, &size));
  uint32_t hosts, used;
  CHECK(smem_partition(&s, 0, &hosts, &size, &used) && hosts == 3u << 16 && used == 32 + 16 + 344 + 16 + 32);
  CHECK(!smem_partition(&s, 2, &hosts, &size, &used));
  // 别的处理器之间的分区：只报告表里的内容，不去读分区本身
  word(total - 4096 + 44, 5 | 3 << 16);
  CHECK(smem_partition(&s, 0, &hosts, &size, &used) && hosts == (5 | 3u << 16) && size == privateSize && used == 0);
  word(total - 4096 + 44, 0 | 3 << 16);
  // 损坏的内容
  word(privateAt + 32 + 4, 0xfffffff8);
  CHECK(!smem_find(&s, 3, 478, &at, &size) && smem_allocate(&s, 3, 479, 8, &at) == -3);
  word(privateAt + 12, 0xfffffff0);
  CHECK(!smem_find(&s, 3, 478, &at, &size) && smem_allocate(&s, 3, 479, 8, &at) == -2);
  word(total - 4096 + 8, 1000);
  CHECK(smem_open(&s, memory, total) == 3);
  word(192, 0);
  CHECK(smem_open(&s, memory, total) == 1);
  build(10);
  CHECK(smem_open(&s, memory, total) == 2);
  // 公共部分是一张总表的版本
  build(11);
  word(208 + 16 * 137, 1); word(208 + 16 * 137 + 4, 0x3000); word(208 + 16 * 137 + 8, 96);
  CHECK(smem_open(&s, memory, total) == 0);
  CHECK(smem_find(&s, SMEM_GLOBAL, 137, &at, &size) && at == 0x3000 && size == 96);
  word(208 + 16 * 137 + 8, total);
  CHECK(!smem_find(&s, SMEM_GLOBAL, 137, &at, &size));
}

// ---- 状态位 ----

static void states(void) {
  uint32_t ours[SMP2P_BYTES / 4], theirs[SMP2P_BYTES / 4] = {0}, value = 0;
  memset(ours, 0xff, sizeof ours);
  smp2p_prepare(ours, 0, 3);
  CHECK(!smp2p_read(theirs, "slave-kernel", &value));
  const int stop = smp2p_add(ours, "master-kernel"), sleep = smp2p_add(ours, "sleepstate");
  CHECK(stop == 0 && sleep == 1);
  smp2p_publish(ours);
  smp2p_set(ours, sleep, 5);
  CHECK(smp2p_read(ours, "sleepstate", &value) && value == 5 && smp2p_read(ours, "master-kernel", &value) && !value);
  CHECK(!memcmp(ours, "$SMP", 4) && ours[1] == 0x101 && ours[2] == 3u << 16 && ours[3] == (16 | 2 << 16));
  CHECK(!memcmp(&ours[5], "master-kernel\0\0\0", 16) && !memcmp(&ours[10], "sleepstate\0\0\0\0\0\0", 16));
  smp2p_prepare(theirs, 3, 0);
  smp2p_set(theirs, smp2p_add(theirs, "slave-kernel"), SMP2P_READY | SMP2P_HANDOVER);
  CHECK(!smp2p_read(theirs, "slave-kernel", &value));                         // 还没有写标记
  smp2p_publish(theirs);
  CHECK(smp2p_read(theirs, "slave-kernel", &value) && value == 6 && !smp2p_read(theirs, "slave", &value));
  CHECK(!smp2p_answer_restart(ours, theirs));
  theirs[4] = 1;
  CHECK(smp2p_answer_restart(ours, theirs) && ours[4] == 2 && !smp2p_answer_restart(ours, theirs));
  theirs[4] = 0;
  CHECK(smp2p_answer_restart(ours, theirs) && ours[4] == 0);
  char name[17];
  CHECK(smp2p_entry(ours, 1, name, &value) && !strcmp(name, "sleepstate") && value == 5 && !smp2p_entry(ours, 2, name, &value));
  // 编号的方向：平板的设备树 qcom,smp2p-dsps 是 <481 430>，qcom,smp2p-adsp 是 <443 429>，先列对方写的
  CHECK(smp2p_item(3, 0) == 481 && smp2p_item(0, 3) == 430 && smp2p_item(2, 0) == 443 && smp2p_item(0, 2) == 429);
  CHECK(smp2p_item(5, 0) == 94 && smp2p_item(0, 5) == 432 && !smp2p_item(0, 0) && !smp2p_item(4, 0) && !smp2p_item(0, 9));
  // 写的一方说自己只有两格时，不去读后面的内容
  theirs[3] = 2 | 9 << 16;
  CHECK(smp2p_entry(theirs, 1, name, &value) && !smp2p_entry(theirs, 2, name, &value));
  for (int i = 2; i < 16; i++) CHECK(smp2p_add(ours, "x") == i);
  CHECK(smp2p_add(ours, "y") == -1);
}

// ---- AOP ----

struct aop { uint32_t words[64]; unsigned kicks, dead; char text[65]; };
static uint32_t aopRead(void *c, unsigned at) { return ((struct aop *)c)->words[at / 4]; }
static void aopWrite(void *c, unsigned at, uint32_t v) { ((struct aop *)c)->words[at / 4] = v; }
static void aopRest(void *c) { (void)c; }
static void aopKick(void *c) {
  struct aop *a = c;
  uint32_t *w = a->words;
  a->kicks++;
  if (a->dead) return;
  if (w[0x24 / 4] == 0xffff) w[0x28 / 4] = 0xffff;
  if (w[0x2c / 4] == 0xffff) { w[0x30 / 4] = 0xffff; w[0x14 / 4] = 0xffff; }
  if (w[0x80 / 4]) { memcpy(a->text, &w[0x84 / 4], 64); w[0x80 / 4] = 0; }
}
static void aopMail(void) {
  struct aop a = {{0}, 0, 0, {0}};
  struct aop_mail m = {&a, aopRead, aopWrite, aopKick, aopRest, 0, 0};
  CHECK(aop_mail_open(&m) == 1);
  a.words[0] = 0x4d41494c;
  CHECK(aop_mail_open(&m) == 2);
  a.words[1] = 1;
  CHECK(aop_mail_open(&m) == 3 && !a.kicks);
  a.words[0x34 / 4] = 0x60; a.words[0x38 / 4] = 0x80; a.words[0x0c / 4] = 0xffff;
  a.dead = 1;
  CHECK(aop_mail_open(&m) == 4);
  a.dead = 0;
  CHECK(aop_mail_open(&m) == 0 && a.words[0x10 / 4] == 0xffff && a.words[0x18 / 4] == 0xffff);
  CHECK(aop_mail_send(&m, "{class: image, res: load_state, name: slpi, val: on}") == 0);
  CHECK(!strcmp(a.text, "{class: image, res: load_state, name: slpi, val: on}"));
  CHECK(aop_mail_send(&m, "0123456789012345678901234567890123456789012345678901234567890123") == 1);
  a.dead = 1;
  CHECK(aop_mail_send(&m, "x") == 3 && a.words[0x80 / 4] == 0);
}

int main(int count, char **arguments) {
  images();
  for (int i = 1; i + 1 < count; i += 2) realImage(arguments[i], (uint32_t)strtoul(arguments[i + 1], NULL, 0));
  sharedMemory();
  states();
  aopMail();
  PASS("memory");
}
