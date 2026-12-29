/** @file
  SM8250 在 SEC 阶段的最小初始化。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <PiPei.h>
#include <ResetMark.h>
#include <Library/ArmSmmuDetachLib.h>
#include <Library/IoLib.h>
#include <Library/PlatformSecLib.h>

// APSS 看门狗，ABL 启动它后期望内核接管
#define APSS_WDT_ENABLE  0x17C10008

VOID
PlatformInitialize (
  VOID
  )
{
  // 显示控制器仍在扫描 ABL 点亮的 framebuffer，它的 SMMU 流不能断开
  STATIC CONST UINT16  DisplayStreams[] = { 0x820, 0x821, 0x822, 0xC20, 0xC21, 0xC22 };

  MmioWrite32 (APSS_WDT_ENABLE, 0);
  ArmSmmuDetach (DisplayStreams, ARRAY_SIZE (DisplayStreams));

  // QEMU 没有这些寄存器
 #ifndef QEMU_TEST
  MarkResetToRecovery ();
 #endif
}
