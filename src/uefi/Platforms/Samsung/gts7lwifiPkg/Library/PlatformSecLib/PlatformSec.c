/** @file
  SM8250 在 SEC 阶段的最小初始化。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <PiPei.h>
#include <BootStreams.h>
#include <ResetMark.h>
#include <Library/ArmSmmuDetachLib.h>
#include <Library/IoLib.h>
#include <Library/PlatformSecLib.h>

// APSS 看门狗，ABL 启动它后期望内核接管
#define APSS_WDT_ENABLE  0x17C10008

// apps SMMU（SMMUv2）
#define SMMU_BASE     0x15000000
#define SMMU_ID0      (SMMU_BASE + 0x20)
#define SMMU_SMR(n)   (SMMU_BASE + 0x800 + 4 * (n))
#define SMMU_S2CR(n)  (SMMU_BASE + 0xC00 + 4 * (n))

// PS_HOLD，写 0 即重启
#define PS_HOLD  0x0C264000

BOOT_STREAMS  gBootStreams;

STATIC
VOID
RecordBootStreams (
  VOID
  )
{
  UINT32  Groups = MIN (MmioRead32 (SMMU_ID0) & 0xFF, 128);
  UINT32  Match;

  gBootStreams.Global = MmioRead32 (SMMU_BASE);
  for (UINT32 Group = 0; Group < Groups; Group++) {
    Match = MmioRead32 (SMMU_SMR (Group));
    if ((Match & BIT31) == 0) {
      continue;
    }

    if (gBootStreams.Count < BOOT_STREAMS_MAX) {
      gBootStreams.Entry[gBootStreams.Count].Group  = Group;
      gBootStreams.Entry[gBootStreams.Count].Match  = Match;
      gBootStreams.Entry[gBootStreams.Count].Action = MmioRead32 (SMMU_S2CR (Group));
    }

    gBootStreams.Count++;
  }
}

VOID
PlatformInitialize (
  VOID
  )
{
  // 这些 SMMU 流不能断开：
  //   显示控制器仍在扫描 ABL 点亮的 framebuffer；
  //   UFS 由引导程序登记，三星内核也直接沿用，断开后就不能访问内存
  STATIC CONST UINT16  KeptStreams[] = { 0x820, 0x821, 0x822, 0xC20, 0xC21, 0xC22, 0x0E0, 0x4E0 };

  MmioWrite32 (APSS_WDT_ENABLE, 0);
  RecordBootStreams ();
  ArmSmmuDetach (KeptStreams, ARRAY_SIZE (KeptStreams));

  // QEMU 没有这些寄存器
 #ifndef QEMU_TEST
  MarkResetToRecovery ();
 #endif

  // 内核使用 16 KiB 页。启动核心不支持时，内核会在能写日志之前停住，所以直接回 recovery
  __asm__ volatile ("mrs %0, id_aa64mmfr0_el1" : "=r" (gResetMark.MemoryFeatures));
 #ifndef QEMU_TEST
  if ((((gResetMark.MemoryFeatures >> 20) & 0xF) == 0) && gResetMark.SpareWritten && gResetMark.HardReset) {
    MmioWrite32 (PS_HOLD, 0);
  }

 #endif
}
