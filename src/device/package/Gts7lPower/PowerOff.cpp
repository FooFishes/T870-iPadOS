// SPDX-License-Identifier: MIT
// 记录“放开 PS_HOLD 时电源芯片做什么”，只读。
//
// 关机由安全固件的 PSCI SYSTEM_OFF 完成，它最后放开 PS_HOLD。这时断电还是重启，由 PM8150 的 PON 寄存器 0x5a 决定：4 断电，7 冷重启
// （Linux 的 pm8941-pwrkey.c，它在关机前写成 4）。我们的 UEFI 每次开机都写成 7（ResetMark.c），安全固件如果不改回来，关机就会变成重启。
//
// 启动参数 gts7l-poweroff=1：开机和关机时各记录一次 0x5a 和 0x5b。默认 0，不读
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include "PowerOff.h"

namespace {
Spmi *pmic;
int pon = -1;
volatile bool stopping;

void show(const char *when) {
  uint32_t type = 0, enable = 0;
  const bool good = pmic->read(pon, 0x5a, 1, &type) && pmic->read(pon, 0x5b, 1, &enable);
  IOLog("Gts7lPower: %s: ps-hold type %02x enable %02x%s\n", when, type, enable, good ? "" : " (cannot read)");
}
}  // namespace

void powerOffStart(Spmi *spmi, int channel) {
  uint32_t level = 0;
  if (!PE_parse_boot_argn("gts7l-poweroff", &level, sizeof level) || !level || channel < 0) return;
  pmic = spmi;
  pon = channel;
  show("start");
}

bool powerOffStopping() { return stopping; }

// 由 haltRestart 在关机时调用
extern "C" void gts7l_power_off_show(void) {
  if (!pmic) return;
  stopping = true;   // 读按键的线程用同一个通道
  IODelay(40000);
  show("power off");
}
