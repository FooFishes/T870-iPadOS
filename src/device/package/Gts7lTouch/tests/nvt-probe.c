// 在 TWRP 里读触摸芯片，核对 Nt36523.h 里的协议。只选页和读取，不写其他寄存器。
//   nvt-probe <I2C 设备> <毫秒>    先读固件信息，再在这段时间里打印手指数据
// 编译：clang --target=aarch64-linux-gnu -nostdlib -static -ffreestanding -fuse-ld=lld -O2 nvt-probe.c ../Nt36523.c
#include "../../../../partition/syscall.h"
#include "../Nt36523.h"

enum { WRITE = 64, NANOSLEEP = 101 };
#define I2C_RDWR 0x0707
struct message { uint16_t address, flags, length; uint8_t *data; };
struct transfer { struct message *messages; uint32_t count; };

void *memset(void *p, int c, u64 n) { for (u64 i = 0; i < n; i++) ((volatile char *)p)[i] = (char)c; return p; }
void *memcpy(void *d, const void *s, u64 n) { for (u64 i = 0; i < n; i++) ((volatile char *)d)[i] = ((const char *)s)[i]; return d; }

static long file;
static void text(const char *s) { long n = 0; while (s[n]) n++; call(WRITE, 1, (long)s, n, 0); }
static void number(const char *name, unsigned value, unsigned base) {
  char b[12]; int i = 11;
  b[i] = 0;
  do b[--i] = "0123456789abcdef"[value % base]; while (value /= base);
  text(name); text(b + i);
}

static long select_page(unsigned address) {
  uint8_t page[3] = {0xFF, (uint8_t)(address >> 16), (uint8_t)(address >> 8)};
  struct message m = {NVT_ADDRESS, 0, 3, page};
  struct transfer t = {&m, 1};
  return call(IOCTL, file, I2C_RDWR, (long)&t, 0);
}

static long read_at(uint8_t offset, uint8_t *data, uint16_t length) {
  struct message m[2] = {{NVT_ADDRESS, 0, 1, &offset}, {NVT_ADDRESS, 1, length, data}};
  struct transfer t = {m, 2};
  return call(IOCTL, file, I2C_RDWR, (long)&t, 0);
}

static void dump(const char *name, const uint8_t *data, unsigned length) {
  text(name);
  for (unsigned i = 0; i < length; i++) number(data[i] < 16 ? " 0" : " ", data[i], 16);
  text("\n");
}

__attribute__((used)) void start(long *stack) {
  char **arguments = (char **)(stack + 1);
  if (*stack != 3) finish(-22);
  long wait = 0;
  for (char *c = arguments[2]; *c; c++) wait = wait * 10 + (*c - '0');
  file = call(OPENAT, -100, (long)arguments[1], 2, 0);
  if (file < 0) finish(file);

  uint8_t data[NVT_REPORT_SIZE], last = 0;
  struct nvt_info info = {0};
  long result = select_page(NVT_REPORT_PAGE);
  if (result >= 0) result = read_at(NVT_STATE_OFFSET, data, 4);
  if (result < 0) finish(result);
  dump("state", data, 4);
  if ((result = read_at(NVT_INFO_OFFSET, data, NVT_INFO_SIZE)) < 0) finish(result);
  dump("info ", data, NVT_INFO_SIZE);
  if (!nvt_parse_info(data, &info)) finish(-74);
  number("version ", info.version, 16); number(" columns ", info.columns, 10); number(" rows ", info.rows, 10);
  number(" width ", info.width, 10); number(" height ", info.height, 10); text("\n");

  for (long at = 0; at < wait; at += 20) {
    struct nvt_contact c[NVT_CONTACTS];
    if ((result = read_at(0, data, NVT_REPORT_SIZE)) < 0) finish(result);
    if (at == 0) dump("report", data, NVT_REPORT_SIZE);
    int count = nvt_parse_report(data, &info, c);
    if (count < 0) dump("invalid", data, NVT_REPORT_SIZE);
    for (int i = 0; i < count; i++) {
      number("id ", c[i].id, 10); number(" x ", c[i].x, 10); number(" y ", c[i].y, 10);
      number(" size ", c[i].size, 10); text(i + 1 < count ? " | " : "\n");
    }
    if (!count && last) text("up\n");
    last = count > 0;
    long pause[2] = {0, 20000000};
    call(NANOSLEEP, (long)pause, 0, 0, 0);
  }
  finish(0);
}
