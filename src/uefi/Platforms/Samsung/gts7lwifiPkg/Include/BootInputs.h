/** @file
  Bootloader 交给固件的内容，以及它们在本机内存中的位置。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#ifndef GTS7LWIFI_BOOT_INPUTS_H_
#define GTS7LWIFI_BOOT_INPUTS_H_

//
// 三星 ABL 把 ramdisk 放在 0xB0000000 之下、向低地址增长，设备树紧接在它下面。
// 本机实测：ramdisk 0xAFF39000-0xAFFFEB42，设备树 0xAFD38000。
//
#define BOOT_INPUTS_BASE  0xA8000000ULL
#define BOOT_INPUTS_END   0xB0000000ULL

// 内核的 ramoops 区；console 段由 Android 和 TWRP 在重启后导出为 pstore/console-ramoops-0
#define RAMOOPS_BASE          0x9FA00000ULL
#define RAMOOPS_SIZE          0x00100000ULL
#define RAMOOPS_CONSOLE_BASE  (RAMOOPS_BASE + 0x40000)
#define RAMOOPS_CONSOLE_SIZE  0x00040000U

// Linux fs/pstore/ram_core.c 的区段标记 "DBGC"
#define RAMOOPS_SIGNATURE     0x43474244

// UniXNURamDiskDxe 在查看设备树之前总会读取这个写死的地址。本机不用它，但必须能访问
#define PAYLOAD_MAILBOX_BASE  0xA70FF000ULL
#define PAYLOAD_MAILBOX_SIZE  0x1000ULL

#ifndef __ASSEMBLER__
// 汇编入口保存的 x0：ABL 传入的设备树地址
extern UINT64  gBootDeviceTree;
#endif

#endif
