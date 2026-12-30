// SPDX-License-Identifier: MIT
// 关机时让电源芯片断电；关机或重启之后回到系统选择菜单，而不是 TWRP。
//
// 关机由安全固件的 PSCI SYSTEM_OFF 完成，它最后放开 PS_HOLD。这时断电还是重启，由 PM8150 的 PON 寄存器 0x5a 决定：4 断电，7 冷重启
// （Linux 的 pm8941-pwrkey.c，它在关机前写成 4）。我们的 UEFI 每次开机都写成 7（ResetMark.c），安全固件不会改回来，所以关机会变成重启（v143）。
//
// 启动参数
//   gts7l-poweroff=1   开机和关机时各记录一次 0x5a 和 0x5b，只读
//   gts7l-poweroff=2   关机前把 0x5a 改成断电。只在关机时写，重启和 panic 时不写；只写 0x5a 和 0x5b 这两个寄存器
//   gts7l-restart-menu=1   用户关机或重启时，把 0x8f 里“下次进 recovery”的标记清成 0，也就是引导程序自己留下的值。
//                      标记由我们的 UEFI 每次开机写入（ResetMark.c），所以死机、看门狗和 autoreset 之后仍然进 TWRP
//   gts7l-restart-menu=秒数   同上，但只在这个时刻（UNIX 时间）之前清除，供无人值守测试用：第二次重启仍回到 TWRP
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include "PowerOff.h"

namespace {
// 设备树 qcom,spmi@c440000 的 core、cnfg 和 chnls，EE 为 0
constexpr uint64_t coreBase = 0xc440000, ownerBase = 0xc408000, writeBase = 0xc600000;
constexpr unsigned channelMap = 0x900, ownerMap = 0x2700, ponAddress = 0x008, writeStride = 0x10000, channels = 512;
enum ChannelRegister : unsigned { command = 0x00, config = 0x04, status = 0x08, writeData = 0x10 };
enum Pon : uint8_t { subtype = 0x05, control = 0x5a, enable = 0x5b, spare = 0x8f };
constexpr uint32_t secondGeneration = 4, enabled = 0x80, kinds = 0x0f, cutPower = 4;
constexpr uint32_t recovery = 1;   // spare 的 7:1 位。其他取值里有擦除数据等操作，这里只会把它改成 0

Spmi *pmic;
Registers writer;
int pon = -1;
uint32_t level, menu;
bool ready;
volatile bool stopping;

void show(const char *when) {
  uint32_t type = 0, on = 0;
  const bool good = pmic->read(pon, control, 1, &type) && pmic->read(pon, enable, 1, &on);
  IOLog("Gts7lPower: %s: ps-hold type %02x enable %02x%s\n", when, type, on, good ? "" : " (cannot read)");
}

// 写入后读回比较
bool set(Pon which, uint32_t value) {
  uint32_t state = 0, now = 0;
  writer.write(config, 0);
  writer.write(writeData, value);
  writer.write(command, static_cast<uint32_t>(which) << 4);
  for (int i = 0; i < 1000 && !((state = writer.read(status)) & 1); i++) IODelay(1);
  return state == 1 && pmic->read(pon, which, 1, &now) && now == value;
}

// 同一个外设可能对应几个通道，只有归应用处理器所有的那个可以写
bool prepare() {
  Registers core, owners;
  uint32_t kind = 0;
  if (!pmic->read(pon, subtype, 1, &kind) || kind != secondGeneration) return false;
  bool found = false;
  if (core.adopt(mapPhysical(coreBase, 0x2000)) && owners.adopt(mapPhysical(ownerBase, 0x4000)))
    for (unsigned i = 0; i < channels && !found; i++)
      if ((core.read(channelMap + 4 * i) >> 8 & 0xfff) == ponAddress && (owners.read(ownerMap + 4 * i) & 7) == 0)
        found = writer.adopt(mapPhysical(writeBase + writeStride * static_cast<uint64_t>(i), 0x4000, 0));
  core.release();
  owners.release();
  return found;
}
// 清除“下次进 recovery”。不是这个标记就不动
void forgetRecovery() {
  clock_sec_t now = 0;
  clock_usec_t rest = 0;
  uint32_t value = 0;
  clock_get_calendar_microtime(&now, &rest);
  if (menu > 1 && now >= menu) return IOLog("Gts7lPower: too late, next start goes to recovery\n");
  if (!pmic->read(pon, spare, 1, &value) || value >> 1 != recovery) return IOLog("Gts7lPower: spare %02x left alone\n", value);
  IOLog("Gts7lPower: spare %02x cleared: %s, next start shows the menu\n", value, set(spare, value & 1) ? "yes" : "NO");
}
}  // namespace

void powerOffStart(Spmi *spmi, int channel) {
  PE_parse_boot_argn("gts7l-poweroff", &level, sizeof level);
  PE_parse_boot_argn("gts7l-restart-menu", &menu, sizeof menu);
  if ((!level && !menu) || channel < 0) return;
  pmic = spmi;
  pon = channel;
  show("start");
  if (level < 2 && !menu) return;
  ready = prepare();
  IOLog("Gts7lPower: changing what a restart does: %s\n", ready ? "ready" : "not possible");
}

bool powerOffStopping() { return stopping; }

// 由 haltRestart 在关机和重启时调用，panic 时不调用
extern "C" void gts7l_power_off(bool halt) {
  uint32_t type = 0, on = 0;
  if (!pmic || (!halt && proc_selfpid() != 1)) return;   // autoreset 从内核线程重启，用户的重启由 launchd 发起
  stopping = true;   // 读按键的线程用同一个通道
  IODelay(40000);
  if (ready && menu) forgetRecovery();
  if (!halt) return;
  show("power off");
  if (!ready || level < 2 || !pmic->read(pon, control, 1, &type) || !pmic->read(pon, enable, 1, &on)) return;
  // 改类型之前要先关闭，并等待 10 个以上的睡眠时钟周期。无论类型是否写成，都要重新打开，否则 PS_HOLD 不再起作用
  if (set(enable, on & ~enabled)) {
    IODelay(500);
    set(control, (type & ~kinds) | cutPower);
  }
  set(enable, on | enabled);
  show("set to cut the power");
}
