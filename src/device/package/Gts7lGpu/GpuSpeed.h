// SPDX-License-Identifier: MIT
/* 按温控的要求改变图形核心的频率。

   频率由 GMU 改变：发一条消息，等它回答。没有答应和没有回答是两回事：
     拒绝      频率没有变，通道是好的，隔一段时间再问
     没有回答  请求可能还在排队，也可能马上会执行。这条请求一直算数，不再发新的，每秒看一次有没有迟到的回答；
               GMU 已经取走、又过了一阵仍然没有回答，才不再等它
   记录的档位以实测的频率为准，测不清时才相信 GMU 的回答。
   只能由启动以后唯一使用消息队列的那个线程调用，每秒一次。测试在电脑上运行 */
#pragma once
#include <stdbool.h>
#include "AdrenoHfi.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
  GPU_SPEED_TRIES = 10,       /* 同一个目标最多连续失败几次。间隔从 2 秒加倍到 60 秒，一共约六分钟。目标改变后重新计数 */
  GPU_SPEED_PATIENCE = 10,    /* GMU 取走请求以后，最多等几秒 */
  GPU_SPEED_GRACE = 3,        /* 过了几秒还没有降下来，就要由处理器代偿 */
};

struct gpu_speed {
  AdrenoHfi *hfi;
  int (*wait)(void *cookie);  /* 等 1 毫秒，返回 0 */
  unsigned (*clock)(void);    /* 实测的频率，单位千赫兹。测不了时返回 0 */
  uint32_t bandwidth;         /* 一起请求的内存带宽档 */

  unsigned current;           /* 现在的档位，1 到 7；0 表示图形核心没有启动 */
  unsigned goal, tries, pause; /* 要换到哪一档，连续失败了几次，还要过几秒再试 */
  unsigned asked, silent;     /* 发出去还没有回答的档位，0 表示没有；等了几秒 */
  unsigned behind;            /* 比要求的快，已经几秒 */
  unsigned checks;
  bool doubtful;              /* 有一条请求没有等到回答，它仍可能突然生效，所以隔一阵测一次频率 */
  bool broken;                /* 消息队列的内容不对，不能再用 */
  uint32_t error;             /* 以下只用于日志：GMU 说的原因，最近一次测到的频率 */
  unsigned khz;
};

/* wanted 是要换到的档位，awake 表示 GMU 醒着。返回要写进日志的话，没有事时返回 NULL */
const char *gpu_speed_step(struct gpu_speed *speed, unsigned wanted, bool awake);
/* 图形核心的频率是不是跟得上要求。返回 false 时，图形核心的热量要靠降低处理器来抵消 */
bool gpu_speed_follows(const struct gpu_speed *speed);

#ifdef __cplusplus
}
#endif
