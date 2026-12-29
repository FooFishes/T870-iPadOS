/** @file
  建立 DXE 需要的 HOB。

  本平台不使用高通的 UEFI 驱动，所以不需要上游为它们准备的 XBL 接口。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <PiPei.h>
#include <BootInputs.h>
#include <BootStreams.h>
#include <ResetMark.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/PcdLib.h>

// UniXNURamDiskDxe 从这个 HOB 取得设备树地址，再由设备树找到 ramdisk
STATIC EFI_GUID  mEntryArgumentHobGuid = {
  0xDAEE82E6, 0x8090, 0x4E72, { 0xBF, 0xB9, 0x78, 0xC1, 0x3C, 0xD4, 0xE3, 0x59 }
};

EFI_STATUS
EFIAPI
PlatformPeim (
  VOID
  )
{
  DEBUG ((
    DEBUG_ERROR,
    "T870: reset to recovery: imem %x -> %x, spmi %x apid %u status %x, pon %x, spare %x %a, ps-hold type %x %a\n",
    gResetMark.ImemBefore, gResetMark.ImemAfter, gResetMark.ArbiterVersion, gResetMark.Apid, gResetMark.SpmiStatus,
    gResetMark.PonSubtype, gResetMark.SpareBefore, gResetMark.SpareWritten ? "-> 2" : "not written",
    gResetMark.PsHoldBefore, gResetMark.HardReset ? "-> 7" : "not written"
    ));

  DEBUG ((DEBUG_ERROR, "T870: boot core mmfr0 %lx\n", gResetMark.MemoryFeatures));
  DEBUG ((DEBUG_ERROR, "T870: smmu scr0 %x, %u streams from the bootloader\n", gBootStreams.Global, gBootStreams.Count));
  for (UINT32 Index = 0; Index < MIN (gBootStreams.Count, BOOT_STREAMS_MAX); Index++) {
    DEBUG ((
      DEBUG_ERROR,
      "T870: smmu %u: %08x %08x\n",
      gBootStreams.Entry[Index].Group,
      gBootStreams.Entry[Index].Match,
      gBootStreams.Entry[Index].Action
      ));
  }

  BuildFvHob (PcdGet64 (PcdFvBaseAddress), PcdGet32 (PcdFvSize));

  // 只有这一段映射过。地址不在其中时不能访问，否则会在找到原因之前就异常
  if ((gBootDeviceTree < BOOT_INPUTS_BASE) || (gBootDeviceTree >= BOOT_INPUTS_END) || ((gBootDeviceTree & 7) != 0)) {
    DEBUG ((DEBUG_ERROR, "T870: unexpected device tree address 0x%lx\n", gBootDeviceTree));
    return EFI_SUCCESS;
  }

  DEBUG ((DEBUG_ERROR, "T870: device tree at 0x%lx\n", gBootDeviceTree));
  BuildGuidDataHob (&mEntryArgumentHobGuid, &gBootDeviceTree, sizeof (gBootDeviceTree));
  return EFI_SUCCESS;
}
