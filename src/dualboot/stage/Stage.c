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

// 设备树里原来的 ramdisk 位置。改过设备树以后，不管因为什么又要启动安卓，都先改回来
static struct initrd ramdisk;
static struct { uint64_t start; uint32_t length; bool changed; } device_tree;

static uint64_t start_android(void) {
  if (device_tree.changed) {
    fdt_set_initrd(&ramdisk, ramdisk.value[0], ramdisk.value[1]);
    clean_range((const void *)device_tree.start, device_tree.length);
    device_tree.changed = false;
    LOG("android: device tree restored");
  }
  volatile uint32_t *first = (volatile uint32_t *)kernel();
  clean_range((const void *)first, 64);
  first[0] = gImage.original;
  first[4] = gImage.android_room;   // arm64 Image 头部第 16 字节，64 位，高半部分总是 0
  clean_range((const void *)first, 64);
  return (uint64_t)first;
}

// iPadOS 的部分和单独启动时一样：payload 放进 UEFI 认识的内存，设备树的 ramdisk 指向它，再运行 BootShim。
// 能失败的都在这里做完，只写还没有人使用的内存；失败或中途出错时，安卓需要的内容一个字节也没有变
static bool prepare_ipados(uint64_t tree) {
  const uint64_t to = BOOT_INPUTS_BASE, end = to + gImage.payload_size, room = BOOT_INPUTS_END - tree;
  const uint8_t *base = kernel();
  if (tree < BOOT_INPUTS_BASE || tree >= BOOT_INPUTS_END || (tree & 7) || (uint64_t)base + gImage.payload + gImage.payload_size > to) {
    LOG("ipados: unexpected addresses, device tree %lx kernel %lx", (unsigned long)tree, (unsigned long)base);
    return false;
  }
  clean_range((const void *)tree, 64);
  const uint32_t length = fdt_size((const uint8_t *)tree);
  if (!length || length > room || end > tree) { LOG("ipados: device tree %lx size %x does not fit", (unsigned long)tree, length); return false; }
  clean_range((const void *)tree, length);
  if (!fdt_find_initrd((uint8_t *)tree, length, &ramdisk)) { LOG("ipados: no ramdisk in the device tree"); return false; }
  if (ramdisk.value[0] < end && ramdisk.value[1] > to) {
    LOG("ipados: the ramdisk at %lx-%lx is in the way", (unsigned long)ramdisk.value[0], (unsigned long)ramdisk.value[1]);
    return false;
  }
  device_tree.start = tree;
  device_tree.length = length;
  const uint64_t from = (uint64_t)(base + gImage.payload);
  clean_range((const void *)from, gImage.payload_size);
  clean_range((const void *)to, gImage.payload_size);
  copy_exact(to, from, gImage.payload_size);
  clean_range((const void *)to, gImage.payload_size);
  return true;
}

static uint64_t start_ipados(void) {
  const uint64_t to = BOOT_INPUTS_BASE, end = to + gImage.payload_size;
  device_tree.changed = true;
  if (!fdt_set_initrd(&ramdisk, to, end)) return 0;
  clean_range((const void *)device_tree.start, device_tree.length);
  LOG("ipados: ramdisk %lx-%lx, was %lx", (unsigned long)to, (unsigned long)end, (unsigned long)ramdisk.value[0]);
  return (uint64_t)(kernel() + gImage.firmware);
}

// 存储控制器没有确认停下时，哪个系统都不自动启动，先重启：芯片复位以后它一定停了。
// 重启没有生效时，倒计时只用来再试一次；这时才列出安卓，要按键选它，而且控制器确认停下以后才启动
static bool restart_failed;

// 用 UEFI 启动时的同一段代码写“下次进 recovery”的标记，再重启。没有写成就不重启；
// 但控制器没有确认停下时，要紧的是复位，不进 recovery 而是回到这个菜单也可以
static void start_recovery(void) {
  MarkResetToRecovery();
  LOG("recovery: spmi %x apid %u status %x spare %x written %u hard reset %u", gResetMark.ArbiterVersion, gResetMark.Apid,
      gResetMark.SpmiStatus, gResetMark.SpareBefore, gResetMark.SpareWritten, gResetMark.HardReset);
  if ((!gResetMark.SpareWritten || !gResetMark.HardReset) && !storage_unconfirmed()) return;
  write32(PS_HOLD, 0);
  delay_us(2000000);
  LOG("recovery: still running after the reset request");
  restart_failed = storage_unconfirmed();
}

// 一行最多 30 个字符
static const char *note(enum choice failed) {
  if (restart_failed) return failed == CHOICE_ANDROID ? "Still busy: Android blocked" : "Restart failed, trying again";
  if (storage_unconfirmed()) return "Storage busy: must restart";
  if (failed == CHOICE_RECOVERY) return "Recovery restart failed";
  if (storage_stopped()) return "Storage stopped: no iPadOS";
  return failed == CHOICE_IPADOS ? "iPadOS could not start" : "";
}

static enum choice ask(enum choice standard, enum choice failed, bool *confirmed) {
  // 存储控制器停掉以后不列出 iPadOS，默认项也换成安卓；没有确认停下时默认总是 Recovery
  uint8_t order[3], count = 0, shown = 0xff;
  if (!storage_stopped()) order[count++] = CHOICE_IPADOS;
  const uint8_t android = count;
  if (!storage_unconfirmed() || restart_failed) order[count++] = CHOICE_ANDROID;
  order[count++] = CHOICE_RECOVERY;
  struct menu menu;
  uint32_t seconds = ~0u, petted = milliseconds(), missed = 0;
  const bool keys = keys_start();
  menu_start(&menu, count, storage_unconfirmed() ? count - 1 : standard == CHOICE_IPADOS ? 0 : android, petted, gImage.timeout);
  screen_clear();
  screen_line(0, note(failed), false);
  if (restart_failed) screen_line(1, "Or hold Power + Volume Down", false);
  screen_line(6, keys ? "Volume: select  Power: start" : "", false);
  for (;;) {
    const uint32_t now = milliseconds();
    uint8_t pressed = 0;
    const bool valid = keys && keys_read(&pressed);
    if (keys && !valid) missed++;
    const enum menu_result result = valid ? menu_step(&menu, pressed, now) : menu_tick(&menu, now);
    if (menu.selected != shown) {
      for (unsigned i = 0; i < count; i++) screen_line(2 + i, name(order[i]), i == menu.selected);
      shown = menu.selected;
    }
    if (result != MENU_WAIT) {
      *confirmed = result == MENU_CONFIRMED;
      if (missed) LOG("menu: %u key reads failed", missed);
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
  restart_failed = false;
  log_start();
  uint64_t control, level;
  cpu_state(&control, &level);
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
    if (choice == CHOICE_ANDROID || (choice == CHOICE_IPADOS && prepare_ipados(saved[0]))) {
      // 准备好了才保存，免得把不能启动的一项记成默认。保存时控制器也可能停掉，那样 iPadOS 就不能启动了
      if (confirmed && gImage.remember >= 2 && last != CHOICE_NONE && choice != last && storage_save(choice)) last = choice;
      // 用户选了安卓，不等于旧的请求不会再写内存，所以先让控制器停下
      const bool safe = !storage_unconfirmed() || (restart_failed && choice == CHOICE_ANDROID && storage_force_stop());
      const uint64_t target = !safe ? 0 : choice == CHOICE_ANDROID ? start_android() : storage_stopped() ? 0 : start_ipados();
      if (target) { LOG("jump to %lx", (unsigned long)target); return target; }
    }
    failed = choice;
    standard = CHOICE_ANDROID;   // 出了问题，倒计时结束就启动安卓
  }
}

// 任何一步出错都到这里，包括准备 iPadOS 的途中和存储控制器正在工作时
uint64_t StageRescue(uint64_t syndrome, uint64_t link, uint64_t address) {
  LOG("exception: esr %lx elr %lx far %lx, %s", (unsigned long)syndrome, (unsigned long)link, (unsigned long)address,
      storage_unconfirmed() ? "restarting" : "starting Android");
  while (storage_unconfirmed()) start_recovery();   // 这时没有人选安卓，所以只能一直试到重启生效
  return start_android();
}
