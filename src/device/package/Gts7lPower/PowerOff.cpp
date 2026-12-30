// SPDX-License-Identifier: MIT
// 关机时让电源芯片断电；关机或重启之后回到系统选择菜单，而不是 TWRP。
//
// 关机由安全固件的 PSCI SYSTEM_OFF 完成，它最后放开 PS_HOLD。这时断电还是重启，由 PM8150 的 PON 寄存器 0x5a 决定：4 断电，7 冷重启
// （Linux 的 pm8941-pwrkey.c，它在关机前写成 4）。我们的 UEFI 每次开机都写成 7（ResetMark.c），安全固件不会改回来，所以关机会变成重启（v143）。
//
// 写的步骤和失败时的处理在 PowerLogic.c 的 pon_cut_power。没有改成断电时平板仍会重新启动，这时留着“下次进 recovery”的标记：
// 用户要关机，平板却自己开了，停在 TWRP 比又进一次系统安全。标记清掉就不能再写回去，所以最后才清。
//
// 启动参数
//   gts7l-poweroff=1   开机和关机时各记录一次 0x5a 和 0x5b，只读
//   gts7l-poweroff=2   关机前把 0x5a 改成断电。只在关机时写，重启和 panic 时不写；只写 0x5a 和 0x5b 这两个寄存器
//   gts7l-restart-menu=1   用户关机或重启时，把 0x8f 里“下次进 recovery”的标记清成 0，也就是引导程序自己留下的值。
//                      标记由我们的 UEFI 每次开机写入（ResetMark.c），所以死机、看门狗和 autoreset 之后仍然进 TWRP
//   gts7l-restart-menu=秒数   同上，但只在这个时刻（UNIX 时间）之前清除，供无人值守测试用：第二次重启仍回到 TWRP
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include "PowerLogic.h"
#include "PowerOff.h"

namespace {
// 设备树 qcom,spmi@c440000 的 core、cnfg 和 chnls，EE 为 0
constexpr uint64_t coreBase = 0xc440000, ownerBase = 0xc408000, writeBase = 0xc600000;
constexpr unsigned channelMap = 0x900, ownerMap = 0x2700, ponAddress = 0x008, writeStride = 0x10000, channels = 512;
enum ChannelRegister : unsigned { command = 0x00, config = 0x04, status = 0x08, writeData = 0x10 };
constexpr uint8_t subtype = 0x05;
constexpr uint32_t secondGeneration = 4;

Spmi *pmic;
Registers writer;
struct lease channel;         // 读按键的线程用同一个通道，关机时收回
int ponChannel = -1;
uint32_t level, menu;
bool ready;

bool readPon(uint8_t at, uint32_t *value) { return pmic->read(ponChannel, at, 1, value); }

void writePon(uint8_t at, uint32_t value) {
  if (at != PON_CONTROL && at != PON_ENABLE && at != PON_SPARE) return;
  writer.write(config, 0);
  writer.write(writeData, value);
  writer.write(command, static_cast<uint32_t>(at) << 4);
  for (int i = 0; i < 1000 && !(writer.read(status) & 1); i++) IODelay(1);
}

constexpr struct pon port = {readPon, writePon, [](unsigned microseconds) { IODelay(microseconds); }};

void show(const char *when) {
  uint32_t type = 0, on = 0;
  const bool good = readPon(PON_CONTROL, &type) && readPon(PON_ENABLE, &on);
  IOLog("Gts7lPower: %s: ps-hold type %02x enable %02x%s\n", when, type, on, good ? "" : " (cannot read)");
}

// 同一个外设可能对应几个通道，只有归应用处理器所有的那个可以写
bool prepare() {
  Registers core, owners;
  uint32_t kind = 0;
  if (!readPon(subtype, &kind) || kind != secondGeneration) return false;
  bool found = false;
  if (core.adopt(mapPhysical(coreBase, 0x2000)) && owners.adopt(mapPhysical(ownerBase, 0x4000)))
    for (unsigned i = 0; i < channels && !found; i++)
      if ((core.read(channelMap + 4 * i) >> 8 & 0xfff) == ponAddress && (owners.read(ownerMap + 4 * i) & 7) == 0)
        found = writer.adopt(mapPhysical(writeBase + writeStride * static_cast<uint64_t>(i), 0x4000, 0));
  core.release();
  owners.release();
  return found;
}

void forgetRecovery() {
  clock_sec_t now = 0;
  clock_usec_t rest = 0;
  uint32_t value = 0;
  clock_get_calendar_microtime(&now, &rest);
  if (menu > 1 && now >= menu) return IOLog("Gts7lPower: too late, next start goes to recovery\n");
  const enum pon_mark mark = pon_forget_recovery(&port, &value);
  if (mark == PON_MARK_CLEARED || mark == PON_MARK_KEPT)
    return IOLog("Gts7lPower: spare %02x cleared: %s, next start %s\n", value, mark == PON_MARK_CLEARED ? "yes" : "NO", mark == PON_MARK_CLEARED ? "shows the menu" : "goes to recovery");
  IOLog("Gts7lPower: spare %02x left alone%s\n", value, mark == PON_MARK_UNKNOWN ? " (cannot read)" : "");
}

// 等读按键的线程放开通道。它一次只用不到 2 毫秒。到期仍没有放开就不能再用这个通道：两边同时用会写错寄存器
bool takeChannel() {
  unsigned waited = 0;
  lease_close(&channel);
  for (; !lease_idle(&channel) && waited < 300; waited++) IODelay(1000);
  const bool mine = lease_idle(&channel);
  IOLog("Gts7lPower: the button thread %s after %u ms\n", mine ? "let go" : "did NOT let go, nothing is changed and the tablet restarts into recovery", waited);
  return mine;
}

// 返回重启或断电的方式是否已经是用户要的
bool cutPower() {
  show("power off");
  const enum pon_result result = pon_cut_power(&port);
  static const char *const results[] = {"cannot read ps-hold, nothing changed", "set to cut the power", "NOT set, the tablet will restart", "ps-hold stays OFF, hold the power key to restart",
                                        "ps-hold state unknown"};
  show(results[result]);
  return result == PON_CUTS;
}
}  // namespace

void powerOffStart(Spmi *spmi, int number) {
  PE_parse_boot_argn("gts7l-poweroff", &level, sizeof level);
  PE_parse_boot_argn("gts7l-restart-menu", &menu, sizeof menu);
  if ((!level && !menu) || number < 0) return;
  ponChannel = number;
  pmic = spmi;
  show("start");
  if (level < 2 && !menu) return;
  // 只在开机时准备一次，一次读失败不能让这次开机都关不了机
  for (int i = 0; i < 3 && !ready; i++) ready = prepare();
  IOLog("Gts7lPower: changing what a restart does: %s\n", ready ? "ready" : "not possible");
}

bool pmicEnter() { return lease_enter(&channel); }
void pmicLeave() { lease_leave(&channel); }

// 关机（halt）或重启之前由 Gts7lPlatform 调用，panic 时不调用。user 表示重启是用户选的，定时的自动重启传 false，下次仍进 recovery。
// complete 表示数据卷已经卸载、闪存也正常收尾，否则不清标记，让人先有机会查看。
// 是谁发起的由调用者说明：用户的重启到了期限会由内核线程收尾，这里看不出来。同一时刻只能有一个调用者，PS_HOLD 有一小段时间是关着的
extern "C" void gts7l_power_off(bool halt, bool user, bool complete) {
  if (!pmic || (!halt && !user)) return;
  if (!takeChannel()) return;
  const bool cut = halt && level >= 2;
  bool settled = true;
  if (cut && ready) settled = cutPower();
  else if (halt) show("power off");
  if (ready && menu) {
    if (settled && complete) forgetRecovery();
    else IOLog("Gts7lPower: next start goes to recovery%s\n", complete ? "" : ", the shutdown was not complete");
  }
}
