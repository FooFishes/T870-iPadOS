/** @file
  固件一启动就把下次重启的目标写成 recovery。此后无论怎样重启都会进入 TWRP，不用按键。
  Bootloader 读过之后会清除它，因此不影响 TWRP 里选择的正常重启。

  与三星内核对 "reboot recovery" 的处理相同（msm-poweroff.c、sec_debug.c、qpnp-power-on.c）：
    PM8150 的 PON SOFT_RB_SPARE（设备树 qcom,power-on@800）写 recovery。Bootloader 由它决定启动目标
    PS_HOLD 的复位类型设为冷重启。ABL 留下的是热重启，实测那时 Bootloader 会清除标记但不进 recovery
    IMEM 的 restart_reason（设备树 qcom,msm-imem@146bf000/restart_reason@65c）写普通重启

  PON 外设经 SPMI 仲裁器 v5 访问。SOFT_RB_SPARE 的其他取值里有擦除 NV 等操作，只能写这里的值。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <PiPei.h>
#include <ResetMark.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>

#define IMEM_RESTART_REASON      0x146BF65C
#define RESTART_REASON_REBOOT    0x77665501

// 设备树 qcom,spmi@c440000 的 core、chnls、obsrvr、cnfg。EE 为 0
#define ARB_VERSION          0x0C440000
#define ARB_APID_MAP(Apid)   (0x0C440900 + 4 * (Apid))
#define ARB_OWNER(Apid)      (0x0C40A700 + 4 * (Apid))
#define ARB_WRITE(Apid)      (0x0C600000 + 0x10000 * (Apid))
#define ARB_READ(Apid)       (0x0E600000 + 0x80 * (Apid))
#define ARB_CHANNELS         512

// 通道内的寄存器
#define CH_COMMAND           0x00
#define CH_CONFIG            0x04
#define CH_STATUS            0x08
#define CH_WRITE_DATA        0x10
#define CH_READ_DATA         0x18
#define COMMAND_WRITE(Reg)   (((Reg) & 0xFF) << 4)
#define COMMAND_READ(Reg)    ((1U << 27) | (((Reg) & 0xFF) << 4))
#define STATUS_DONE          BIT0

// PM8150：SID 0，PON 外设 0x08
#define PON_PPID             0x008
#define PON_SUBTYPE          0x05
#define PON_SUBTYPE_GEN2     0x04
#define PON_PS_HOLD_CONTROL  0x5A
#define PON_PS_HOLD_ENABLE   0x5B
#define PON_RESET_ENABLE     BIT7
#define PON_HARD_RESET       0x07
#define PON_SOFT_RB_SPARE    0x8F
#define PON_REASON_RECOVERY  0x01

RESET_MARK  gResetMark;

STATIC
BOOLEAN
Transfer (
  IN UINTN   Channel,
  IN UINT32  Command
  )
{
  UINT32  Status;
  UINTN   Try;

  MmioWrite32 (Channel + CH_COMMAND, Command);
  for (Try = 0; Try < 100000; Try++) {
    Status = MmioRead32 (Channel + CH_STATUS);
    if ((Status & STATUS_DONE) != 0) {
      gResetMark.SpmiStatus = Status;
      return Status == STATUS_DONE;
    }
  }

  gResetMark.SpmiStatus = MAX_UINT32;
  return FALSE;
}

STATIC
BOOLEAN
ReadPon (
  IN  UINTN  Apid,
  IN  UINT8  Register,
  OUT UINT8  *Value
  )
{
  MmioWrite32 (ARB_READ (Apid) + CH_CONFIG, 0);
  if (!Transfer (ARB_READ (Apid), COMMAND_READ (Register))) {
    return FALSE;
  }

  *Value = (UINT8)MmioRead32 (ARB_READ (Apid) + CH_READ_DATA);
  return TRUE;
}

// 写入后读回比较
STATIC
BOOLEAN
WritePon (
  IN UINTN  Apid,
  IN UINT8  Register,
  IN UINT8  Value
  )
{
  UINT8  Current;

  MmioWrite32 (ARB_WRITE (Apid) + CH_CONFIG, 0);
  MmioWrite32 (ARB_WRITE (Apid) + CH_WRITE_DATA, Value);
  return Transfer (ARB_WRITE (Apid), COMMAND_WRITE (Register)) && ReadPon (Apid, Register, &Current) && (Current == Value);
}

VOID
MarkResetToRecovery (
  VOID
  )
{
  UINTN  Apid;
  UINT8  Value;
  UINT8  Enable;

  gResetMark.ImemBefore = MmioRead32 (IMEM_RESTART_REASON);
  MmioWrite32 (IMEM_RESTART_REASON, RESTART_REASON_REBOOT);
  gResetMark.ImemAfter = MmioRead32 (IMEM_RESTART_REASON);

  gResetMark.ArbiterVersion = MmioRead32 (ARB_VERSION);
  if ((gResetMark.ArbiterVersion >> 28) != 5) {
    return;
  }

  // 同一外设可能对应多个通道，只有归我们所有的那个可以写
  for (Apid = 0; Apid < ARB_CHANNELS; Apid++) {
    if ((((MmioRead32 (ARB_APID_MAP (Apid)) >> 8) & 0xFFF) == PON_PPID) && ((MmioRead32 (ARB_OWNER (Apid)) & 7) == 0)) {
      break;
    }
  }

  gResetMark.Apid = (UINT32)Apid;
  if ((Apid == ARB_CHANNELS) || !ReadPon (Apid, PON_SUBTYPE, &gResetMark.PonSubtype) ||
      !ReadPon (Apid, PON_PS_HOLD_CONTROL, &gResetMark.PsHoldBefore) ||
      !ReadPon (Apid, PON_PS_HOLD_ENABLE, &Enable) || !ReadPon (Apid, PON_SOFT_RB_SPARE, &gResetMark.SpareBefore))
  {
    return;
  }

  // 第二代 PON 的原因在 7:1 位；本机不是第二代就说明以上推断有误，不写
  if (gResetMark.PonSubtype != PON_SUBTYPE_GEN2) {
    return;
  }

  Value = (gResetMark.SpareBefore & BIT0) | (PON_REASON_RECOVERY << 1);
  gResetMark.SpareWritten = WritePon (Apid, PON_SOFT_RB_SPARE, Value);

  // 改类型之前要先关闭，并等待 10 个以上的睡眠时钟周期
  Value = (gResetMark.PsHoldBefore & 0xF0) | PON_HARD_RESET;
  if (WritePon (Apid, PON_PS_HOLD_ENABLE, Enable & (UINT8) ~PON_RESET_ENABLE)) {
    MicroSecondDelay (500);
    gResetMark.HardReset = WritePon (Apid, PON_PS_HOLD_CONTROL, Value);
    // 无论类型是否写成，都要重新打开，否则 PS_HOLD 不再起作用
    gResetMark.HardReset = WritePon (Apid, PON_PS_HOLD_ENABLE, Enable | PON_RESET_ENABLE) && gResetMark.HardReset;
  }
}
