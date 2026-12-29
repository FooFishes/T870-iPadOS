/** @file
  重启目标标记的结果。SEC 阶段写入时还不能输出日志，由 PlatformPeim 输出。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#ifndef GTS7LWIFI_RESET_MARK_H_
#define GTS7LWIFI_RESET_MARK_H_

typedef struct {
  UINT32     ImemBefore;
  UINT32     ImemAfter;
  UINT32     ArbiterVersion;
  UINT32     Apid;
  UINT32     SpmiStatus;
  UINT8      PonSubtype;
  UINT8      PsHoldBefore;
  UINT8      SpareBefore;
  BOOLEAN    SpareWritten;
  BOOLEAN    HardReset;
  UINT64     MemoryFeatures; // 启动核心的 ID_AA64MMFR0_EL1
} RESET_MARK;

extern RESET_MARK  gResetMark;

VOID
MarkResetToRecovery (
  VOID
  );

#endif
