// 选择程序的主流程：显示菜单，然后把控制权交给安卓内核、我们的 UEFI，或者重启到 TWRP。
//
// 安卓内核留在引导器放它的地方。三星引导器每次把内核放在不同的位置（0xA0080000 加上 0 到 63 个 32 KiB，
// 并把这个偏移告诉安全固件），所以不移动它，只恢复第一条指令。它的 .bss 正好盖住我们，内核启动时自己会清零。
// SPDX-License-Identifier: MIT
#include <PiPei.h>
#include <BootInputs.h>
#include <ResetMark.h>
#include "Hardware.h"
#include "Menu.h"
#include "Record.h"
#include "Stage.h"

#define PS_HOLD 0x0C264000   // 写 0 即重启

// 不用指针表：它需要重定位，而我们没有加载器
static const char *name(enum choice choice) {
  if (choice == CHOICE_ANDROID) return "Android";
  if (choice == CHOICE_IPADOS) return "iPadOS";
  return "Recovery (TWRP)";
}

// 选择程序放在安卓内核开头之后 gImage.stage 字节处
static uint8_t *kernel(void) { return (uint8_t *)&gImage - 8 - gImage.stage; }

static uint64_t start_android(void) {
  volatile uint32_t *first = (volatile uint32_t *)kernel();
  clean_range((const void *)first, 64);
  first[0] = gImage.original;
  first[4] = gImage.android_room;   // arm64 Image 头部第 16 字节，64 位，高半部分总是 0
  clean_range((const void *)first, 64);
  return (uint64_t)first;
}

// iPadOS 的部分和单独启动时一样：payload 放进 UEFI 认识的内存，设备树的 ramdisk 指向它，再运行 BootShim
static uint64_t start_ipados(uint64_t tree) {
  const uint64_t to = BOOT_INPUTS_BASE, end = to + gImage.payload_size, room = BOOT_INPUTS_END - tree;
  const uint8_t *base = kernel();
  if (tree < BOOT_INPUTS_BASE || tree >= BOOT_INPUTS_END || (tree & 7) || (uint64_t)base + gImage.payload + gImage.payload_size > to) {
    LOG("ipados: unexpected addresses, device tree %lx kernel %lx", (unsigned long)tree, (unsigned long)base);
    return 0;
  }
  clean_range((const void *)tree, 64);
  const uint32_t length = fdt_size((const uint8_t *)tree);
  if (!length || length > room || end > tree) { LOG("ipados: device tree %lx size %x does not fit", (unsigned long)tree, length); return 0; }
  clean_range((const void *)tree, length);
  uint64_t old = 0;
  if (!fdt_move_initrd((uint8_t *)tree, length, to, end, &old)) { LOG("ipados: no ramdisk in the device tree"); return 0; }
  clean_range((const void *)tree, length);
  const uint64_t *from = (const uint64_t *)(base + gImage.payload);
  clean_range(from, gImage.payload_size);
  clean_range((const void *)to, gImage.payload_size);
  for (uint64_t at = to; at < end; at += 16, from += 2) __asm__ volatile("ldp x9, x10, [%0]; stp x9, x10, [%1]" ::"r"(from), "r"(at) : "x9", "x10", "memory");
  clean_range((const void *)to, gImage.payload_size);
  LOG("ipados: ramdisk %lx-%lx, was %lx", (unsigned long)to, (unsigned long)end, (unsigned long)old);
  return (uint64_t)(base + gImage.firmware);
}

// 用 UEFI 启动时的同一段代码写“下次进 recovery”的标记，再重启。没有写成就不重启
static void start_recovery(void) {
  MarkResetToRecovery();
  LOG("recovery: spmi %x apid %u status %x spare %x written %u hard reset %u", gResetMark.ArbiterVersion, gResetMark.Apid,
      gResetMark.SpmiStatus, gResetMark.SpareBefore, gResetMark.SpareWritten, gResetMark.HardReset);
  if (!gResetMark.SpareWritten || !gResetMark.HardReset) return;
  write32(PS_HOLD, 0);
  delay_us(2000000);
  LOG("recovery: still running after the reset request");
}

static const char *note(enum choice failed) {
  if (failed == CHOICE_RECOVERY) return "Recovery restart failed";
  return failed == CHOICE_IPADOS ? "iPadOS could not start" : "";
}

static enum choice ask(enum choice standard, enum choice failed, bool *confirmed) {
  static const uint8_t order[] = {CHOICE_IPADOS, CHOICE_ANDROID, CHOICE_RECOVERY};
  struct menu menu;
  uint8_t shown = 0xff;
  uint32_t seconds = ~0u, petted = milliseconds();
  const bool keys = keys_start();
  menu_start(&menu, sizeof order, standard == CHOICE_IPADOS ? 0 : 1, petted, gImage.timeout);
  screen_clear();
  screen_line(0, note(failed), false);
  screen_line(6, keys ? "Volume: select  Power: start" : "", false);
  for (;;) {
    const uint32_t now = milliseconds();
    uint8_t pressed = 0;
    if (keys && !keys_read(&pressed)) pressed = 0;
    const enum menu_result result = menu_step(&menu, pressed, now);
    if (menu.selected != shown) {
      for (unsigned i = 0; i < sizeof order; i++) screen_line(2 + i, name(order[i]), i == menu.selected);
      shown = menu.selected;
    }
    if (result != MENU_WAIT) {
      *confirmed = result == MENU_CONFIRMED;
      LOG("menu: %s by %s", name(order[menu.selected]), *confirmed ? "key" : "timeout");
      return order[menu.selected];
    }
    if (menu_seconds(&menu, now) != seconds) {
      seconds = menu_seconds(&menu, now);
      char text[] = " starts in 00 s";
      char line[32];
      unsigned n = 0;
      for (const char *p = name(order[menu.standard]); *p; p++) line[n++] = *p;
      text[11] = seconds >= 10 ? (char)('0' + seconds / 10 % 10) : ' ';
      text[12] = (char)('0' + seconds % 10);
      for (const char *p = text; *p; p++) line[n++] = *p;
      line[n] = 0;
      screen_line(7, line, false);
    }
    if (now - petted >= 1000) { watchdog_pet(); petted = now; }
    delay_us(20000);
  }
}

uint64_t StageMain(const uint64_t *saved) {
  log_start();
  uint64_t control, level;
  __asm__ volatile("mrs %0, sctlr_el1; mrs %1, CurrentEL" : "=r"(control), "=r"(level));
  LOG("x0 %lx x1 %lx x2 %lx x3 %lx sctlr %lx el %lx", (unsigned long)saved[0], (unsigned long)saved[1], (unsigned long)saved[2], (unsigned long)saved[3],
      (unsigned long)control, (unsigned long)(level >> 2));
  LOG("kernel at %lx, first instruction %x, default %u, wait %u ms, remember %u, watchdog %x", (unsigned long)kernel(), *(volatile uint32_t *)kernel(),
      gImage.choice, gImage.timeout, gImage.remember, read32(0x17C10008));
  enum choice standard = (enum choice)gImage.choice, last = CHOICE_NONE, failed = CHOICE_NONE;
  if (gImage.remember) last = storage_load();
  if (last != CHOICE_NONE) standard = last;
  for (;;) {
    bool confirmed;
    const enum choice choice = ask(standard, failed, &confirmed);
    screen_clear();
    screen_line(3, name(choice), false);
    if (choice == CHOICE_RECOVERY) start_recovery();
    if (choice == CHOICE_ANDROID || choice == CHOICE_IPADOS) {
      if (confirmed && gImage.remember >= 2 && last != CHOICE_NONE && choice != last && storage_save(choice)) last = choice;
      const uint64_t target = choice == CHOICE_ANDROID ? start_android() : start_ipados(saved[0]);
      if (target) { LOG("jump to %lx", (unsigned long)target); return target; }
    }
    failed = choice;
    standard = CHOICE_ANDROID;   // 出了问题，倒计时结束就启动安卓
  }
}

uint64_t StageRescue(uint64_t syndrome, uint64_t link, uint64_t address) {
  LOG("exception: esr %lx elr %lx far %lx, starting Android", (unsigned long)syndrome, (unsigned long)link, (unsigned long)address);
  return start_android();
}
