/** @file
  引导程序在 SMMU 里登记的 stream。SEC 阶段断开它们之前记录，由 PlatformPeim 输出。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#ifndef GTS7LWIFI_BOOT_STREAMS_H_
#define GTS7LWIFI_BOOT_STREAMS_H_

#define BOOT_STREAMS_MAX  32

typedef struct {
  UINT32    Global;    // sCR0
  UINT32    Count;     // 有效条目的总数，可能大于 BOOT_STREAMS_MAX
  struct {
    UINT32    Group;
    UINT32    Match;   // SMR
    UINT32    Action;  // S2CR
  } Entry[BOOT_STREAMS_MAX];
} BOOT_STREAMS;

extern BOOT_STREAMS  gBootStreams;

#endif
