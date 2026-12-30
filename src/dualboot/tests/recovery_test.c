// 菜单里的“Recovery”用的是 src/uefi 的 ResetMark.c。这里用模拟的 SPMI 仲裁器确认它在没有 EDK2 的环境里行为不变：
// 只写三个地方，数值与真机上验证过的相同。由 run.sh 编译运行
#include <PiPei.h>
#include <ResetMark.h>
#include <stdio.h>
#include <string.h>
#include "../stage/shim/Library/IoLib.h"

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("失败 %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)

enum { APID = 13 };
static uint8_t pon[256];
static uint32_t imem, subtype_owner, read_value, write_value;
static struct { uint8_t at, value; } log_[16];
static int written, strange;
static bool stuck;

void delay_us(uint32_t us) { CHECK(us >= 312); }   // 10 个 32 kHz 周期

UINT32 MmioRead32(UINTN a) {
  if (a == 0x146BF65C) return imem;
  if (a == 0x0C440000) return 0x50010000;
  if (a >= 0x0C440900 && a < 0x0C440900 + 4 * 512) return (a - 0x0C440900) / 4 == APID || (a - 0x0C440900) / 4 == 5 ? 0x008 << 8 : 0xfff00;
  if (a >= 0x0C40A700 && a < 0x0C40A700 + 4 * 512) return (a - 0x0C40A700) / 4 == APID ? subtype_owner : 1;   // 5 号属于别人
  if (a == 0x0E600000 + 0x80 * APID + 0x08 || a == 0x0C600000 + 0x10000 * APID + 0x08) return stuck ? 0 : 1;
  if (a == 0x0E600000 + 0x80 * APID + 0x18) return read_value;
  strange++;
  return 0;
}

UINT32 MmioWrite32(UINTN a, UINT32 v) {
  if (a == 0x146BF65C) imem = v;
  else if (a == 0x0E600000 + 0x80 * APID + 0x04 || a == 0x0C600000 + 0x10000 * APID + 0x04) CHECK(v == 0);
  else if (a == 0x0E600000 + 0x80 * APID) { CHECK((v & 0xf800000f) == 1u << 27); read_value = pon[v >> 4 & 0xff]; }
  else if (a == 0x0C600000 + 0x10000 * APID + 0x10) write_value = v;
  else if (a == 0x0C600000 + 0x10000 * APID) {
    CHECK((v & 0xf800000f) == 0);
    pon[v >> 4 & 0xff] = (uint8_t)write_value;
    if (written < 16) { log_[written].at = (uint8_t)(v >> 4); log_[written].value = (uint8_t)write_value; }
    written++;
  } else strange++;
  return v;
}

static void reset(void) {
  memset(pon, 0, sizeof pon);
  memset(&gResetMark, 0, sizeof gResetMark);
  pon[0x05] = 4; pon[0x5a] = 1; pon[0x5b] = 0x80; pon[0x8f] = 0;
  imem = 0xA5FC834D; subtype_owner = 0; written = strange = 0; stuck = false;
}

int main(void) {
  reset();
  MarkResetToRecovery();
  CHECK(gResetMark.SpareWritten && gResetMark.HardReset && gResetMark.Apid == APID && !strange);
  CHECK(imem == 0x77665501 && pon[0x8f] == 2 && pon[0x5a] == 7 && pon[0x5b] == 0x80);
  CHECK(written == 4 && log_[0].at == 0x8f && log_[1].at == 0x5b && log_[1].value == 0 && log_[2].at == 0x5a && log_[3].at == 0x5b);
  reset();                       // 外设不归我们所有：不写
  subtype_owner = 2;
  MarkResetToRecovery();
  CHECK(!gResetMark.SpareWritten && !written);
  reset();                       // 仲裁器没有回答：不写，也不卡住
  stuck = true;
  MarkResetToRecovery();
  CHECK(!gResetMark.SpareWritten && !written);
  reset();                       // 不是第二代 PON：不写
  pon[0x05] = 1;
  MarkResetToRecovery();
  CHECK(!gResetMark.SpareWritten && !written);
  printf("%d 项检查，%d 项失败\n", checks, failures);
  return failures != 0;
}
