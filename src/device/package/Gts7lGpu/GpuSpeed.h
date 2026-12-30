// SPDX-License-Identifier: MIT
/* 按温控的要求改变图形核心的频率。

   频率由 GMU 改变：发一条消息，等它回答。没有答应和没有回答是两回事：
     拒绝      频率没有变，通道是好的，隔一段时间再问。一直拒绝也每分钟问一次，不然它恢复了也不知道
     没有回答  请求可能还在排队，也可能马上会执行。这条请求一直算数，不再发新的，每秒看一次有没有迟到的回答；
               GMU 已经取走、又过了一阵仍然没有回答，才不再等它
   记录的档位以实测的频率为准。测不清时先相信 GMU 的回答或者上次测清的结果，隔一阵再测，直到测清；太久没有测清就不再相信。
   只能由启动以后唯一使用消息队列的那个线程调用，每秒一次。参数 now 是现在的时间，单位毫秒，不能是 0。测试在电脑上运行 */
#pragma once
#include <stdbool.h>
#include "AdrenoHfi.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
  GPU_SPEED_TRIES = 10,       /* 同一个目标连续失败这么多次以后不再写日志。间隔从 2 秒加倍到 60 秒，以后一直是 60 秒 */
  GPU_SPEED_PATIENCE = 10,    /* GMU 取走请求以后，最多等几秒 */
  /* 以下单位是毫秒 */
  GPU_SPEED_CHECK = 10000,    /* 没有测清时，隔多久再测 */
  GPU_SPEED_AGAIN = 60000,    /* 测清以后也隔这么久再测一次：睡眠、复位或者别的程序的要求可能让频率自己变回去 */
  GPU_SPEED_GRACE = 3000,     /* 过了这么久还没有降下来，就要由处理器代偿 */
  GPU_SPEED_TRUST = 30000,    /* 从第一次测不清起，最多再相信这么久 */
  GPU_SPEED_STALE = 5000,     /* 这么久没有调用 gpu_speed_step，以前的结论就不算数 */
};

struct gpu_speed {
  AdrenoHfi *hfi;
  int (*wait)(void *cookie);  /* 等 1 毫秒，返回 0 */
  unsigned (*clock)(void);    /* 实测的频率，单位千赫兹。测不了时返回 0 */
  uint32_t bandwidth;         /* 一起请求的内存带宽档 */

  unsigned current;           /* 现在的档位，1 到 7；0 表示图形核心没有启动 */
  unsigned goal, tries, pause; /* 要换到哪一档，连续失败了几次，还要过几秒再试 */
  unsigned asked, silent;     /* 发出去还没有回答的档位，0 表示没有；等了几秒 */
  uint64_t behind;            /* 从什么时候起比要求的快，0 表示没有 */
  uint64_t unsure;            /* 从什么时候起，current 没有测清：只是 GMU 说的，以前测过、这次测不清，或者 GMU 没有醒着。0 表示测清了 */
  uint64_t measured;          /* 上一次测频率的时间，不管测没测清。0 表示还没有测过，或者要马上测 */
  bool lost;                  /* 有一条请求没有等到回答，它仍可能突然生效，所以也要隔一阵测一次频率 */
  bool broken;                /* 消息队列的内容不对，不能再用 */
  uint32_t error;             /* 以下只用于日志：GMU 说的原因，最近一次测到的频率 */
  unsigned khz;
};

/* wanted 是要换到的档位，awake 表示 GMU 醒着。返回要写进日志的话，没有事时返回 NULL */
const char *gpu_speed_step(struct gpu_speed *speed, unsigned wanted, bool awake, uint64_t now);
/* 到什么时候为止，可以认为图形核心的频率跟得上要求。过了这个时间，图形核心的热量要靠降低处理器来抵消。
   返回时间而不是对错：温控在另一个线程，这个线程停住时它也能看出来 */
uint64_t gpu_speed_trusted_until(const struct gpu_speed *speed, uint64_t now);

#ifdef __cplusplus
}
#endif
