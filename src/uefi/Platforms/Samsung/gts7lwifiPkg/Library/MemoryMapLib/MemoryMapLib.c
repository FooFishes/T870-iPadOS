/** @file
  SM-T870 的内存表。数值来自本机设备树和 /proc/iomem，见 t870/hardware.md。

  没有列出的 DRAM 不会被映射，也就不会被访问。安全监控、TIMA、RKP 和协处理器固件都属于这一类。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <BootInputs.h>
#include <Library/MemoryMapLib.h>

#define RAM(Name, Base, Length, Type, Cache) \
  { Name, Base, Length, AddMem, SYS_MEM, SYS_MEM_CAP, Type, Cache }
#define RESERVED(Name, Base, Length, Caps, Cache) \
  { Name, Base, Length, AddMem, MEM_RES, Caps, Reserv, Cache }
#define REGISTERS(Name, Base, Length) \
  { Name, Base, Length, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE }

STATIC EFI_MEMORY_REGION_DESCRIPTOR  mMemoryMap[] = {
  // 协处理器固件结束于 0x90a00000，framebuffer 从 0x9c000000 开始，中间是空闲内存
  RAM ("DXE Heap", 0x91000000, 0x0AC00000, Conv, WRITE_BACK_XN),
  RESERVED ("Display Reserved", 0x9C000000, 0x02400000, SYS_MEM_CAP, WRITE_THROUGH_XN),
  RESERVED ("Crash Log", RAMOOPS_BASE, RAMOOPS_SIZE, UNCACHEABLE, UNCACHED_UNBUFFERED_XN),
  RAM ("UEFI FD", 0x9FC00000, 0x00300000, BsData, WRITE_BACK),
  RAM ("UEFI Stack", 0x9FF90000, 0x00040000, BsData, WRITE_BACK_XN),
  RESERVED ("Payload Mailbox", PAYLOAD_MAILBOX_BASE, PAYLOAD_MAILBOX_SIZE, SYS_MEM_CAP, WRITE_BACK_XN),
  RESERVED ("Boot Inputs", BOOT_INPUTS_BASE, BOOT_INPUTS_END - BOOT_INPUTS_BASE, SYS_MEM_CAP, WRITE_BACK_XN),
  // 内核窗口从这里到内存顶端。0x100000000 起的 0x0AD00000 是三星的转储区，不用，对内核是窗口里的空洞。
  // DXE 自高地址向下分配，用顶部的一小段
  RAM ("Low Memory", 0xC0000000, 0x40000000, Conv, WRITE_BACK_XN),
  RAM ("High Memory", 0x10AD00000, 0x175300000, Conv, WRITE_BACK_XN),

  REGISTERS ("SMMU", 0x15000000, 0x00100000),
  // 看门狗、GICv3 和定时器
  REGISTERS ("APSS_HM", 0x17800000, 0x00800000),
#ifdef QEMU_TEST
  REGISTERS ("QEMU GIC", 0x08000000, 0x01000000),
#endif
};

VOID
GetMemoryMap (
  OUT EFI_MEMORY_REGION_DESCRIPTOR  **MemoryDescriptor,
  OUT UINT8                         *MemoryDescriptorCount
  )
{
  *MemoryDescriptor      = mMemoryMap;
  *MemoryDescriptorCount = ARRAY_SIZE (mMemoryMap);
}
