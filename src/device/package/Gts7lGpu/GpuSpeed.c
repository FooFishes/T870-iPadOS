// SPDX-License-Identifier: MIT
// 说明见 GpuSpeed.h
#include "GpuSpeed.h"

enum { SpeedRequest = 30, AnswerWords = 16, AnswerPolls = 200 };   // 30 是 GX_BW_PERF_VOTE

// 各档的频率，单位千赫兹。相邻两档至少差 6%，实测允许差 2%
static const unsigned frequencies[] = {0, 305000, 400000, 441600, 490000, 525000, 587000, 670000};

static unsigned level_at(unsigned khz) {
  for (unsigned i = 1; i < sizeof(frequencies) / sizeof(frequencies[0]); i++) {
    const unsigned off = khz > frequencies[i] ? khz - frequencies[i] : frequencies[i] - khz;
    if (off <= frequencies[i] / 50) return i;
  }
  return 0;
}

// 实测现在是哪一档，测清了就记下来。连续两次一致才算，返回 0 表示测不清：以前测清过的也从这时起存疑，隔一阵再测，太久就不再相信
static unsigned measure(struct gpu_speed *s, uint64_t now) {
  s->measured = now;
  s->khz = s->clock();
  const unsigned level = level_at(s->khz);
  if (!level || level != level_at(s->clock())) {
    if (!s->unsure) s->unsure = now;
    return 0;
  }
  s->current = level;
  s->unsure = 0;
  return level;
}

static const char *failed(struct gpu_speed *s, const char *what) {
  s->tries++;
  s->pause = s->tries < 6 ? 1u << s->tries : 60;
  return s->tries < GPU_SPEED_TRIES ? what : s->tries == GPU_SPEED_TRIES ? "failed many times, asking once a minute from now on" : NULL;
}

// 要求换到 level 的请求有了结果
static const char *answered(struct gpu_speed *s, AdrenoHfiStatus status, unsigned level, uint64_t now) {
  if (status == AdrenoHfiNoSpace) return failed(s, "no room for a request");
  if (status != AdrenoHfiSuccess && status != AdrenoHfiFirmwareError && status != AdrenoHfiTimeout) {
    s->broken = true;
    return "the message queue is damaged, no more requests";
  }
  // 上游在拒绝和超时以后都不再使用通道，那是启动阶段的规则。每条回答都带着请求的序号，
  // 迟到的旧回答会被 AdrenoHfiPoll 跳过，不会当成新请求的，所以这两种情况可以继续用
  s->hfi->poisoned = 0;
  const unsigned real = measure(s, now);
  if (status == AdrenoHfiTimeout) {
    s->asked = level;
    s->silent = 0;
    return "no answer yet";
  }
  s->hfi->pending_header = 0;
  s->asked = 0;
  if (status == AdrenoHfiFirmwareError) return failed(s, "refused");
  if (real && real != level) return failed(s, "agreed, but the clock did not change");
  s->lost = false;   // GMU 按顺序执行，以前的请求不会再生效
  s->pause = 0;
  if (real) { s->tries = 0; return "changed"; }
  // 失败的次数要等测清以后才能清零
  s->current = level;
  return "agreed, the clock is not measured yet";
}

// GMU 有没有取走所有的请求。共享内存里第一个队列的头从第 6 个字开始，其中第 10、11 个字是读到和写到的位置
static bool taken(const AdrenoHfi *hfi) { return hfi->shared[6 + 10] == hfi->shared[6 + 11]; }

static const char *collect(struct gpu_speed *s, uint64_t now) {
  uint32_t answer[AnswerWords];
  size_t count = 0;
  const AdrenoHfiStatus status = AdrenoHfiPoll(s->hfi, answer, AnswerWords, &count, &s->error);
  if (status != AdrenoHfiEmpty) return answered(s, status, s->asked, now);
  s->silent++;
  if (s->silent < GPU_SPEED_PATIENCE) return NULL;
  // 还在队列里的请求收不回来，再发只会越积越多
  if (!taken(s->hfi)) return s->silent == GPU_SPEED_PATIENCE ? "the GMU does not take requests" : NULL;
  s->hfi->pending_header = 0;
  s->asked = 0;
  s->lost = true;
  measure(s, now);
  return failed(s, "never answered");
}

static const char *follow(struct gpu_speed *s, unsigned wanted, bool awake, uint64_t now) {
  if (s->goal != wanted) {
    s->goal = wanted;
    s->tries = 0;
    if (s->pause > 2) s->pause = 2;
  }
  if (!awake) {
    // 睡着时频率可能变，也可能只是状态读错了。从这时起存疑，太久就不再相信；醒来先测，不等下一次复测
    if (!s->unsure) s->unsure = now;
    s->measured = 0;
    return NULL;
  }
  if (s->asked) return collect(s, now);
  if (now - s->measured >= (s->lost || s->unsure ? GPU_SPEED_CHECK : GPU_SPEED_AGAIN)) {
    const bool unsure = s->unsure;
    if (measure(s, now) && unsure && s->current != wanted) return failed(s, "the clock is not at the level it should be");
  }
  if (s->current == wanted) {
    if (!s->unsure) s->tries = s->pause = 0;
    return NULL;
  }
  if (s->pause) { s->pause--; return NULL; }
  const uint32_t vote[3] = {1, wanted, s->bandwidth};   // 1：执行完再回答
  uint32_t answer[AnswerWords];
  size_t count = 0;
  return answered(s, AdrenoHfiExchange(s->hfi, SpeedRequest, vote, 3, AnswerPolls, s->wait, answer, AnswerWords, &count, &s->error), wanted, now);
}

const char *gpu_speed_step(struct gpu_speed *s, unsigned wanted, bool awake, uint64_t now) {
  if (!s->current || s->broken) return NULL;
  const char *what = follow(s, wanted, awake, now);
  if (s->current <= wanted) s->behind = 0;
  else if (!s->behind) s->behind = now;
  return what;
}

uint64_t gpu_speed_trusted_until(const struct gpu_speed *s, uint64_t now) {
  if (!s->current || s->broken) return 0;
  uint64_t until = now + GPU_SPEED_STALE;
  if (s->behind && s->behind + GPU_SPEED_GRACE < until) until = s->behind + GPU_SPEED_GRACE;
  if (s->unsure && s->unsure + GPU_SPEED_TRUST < until) until = s->unsure + GPU_SPEED_TRUST;
  return until;
}
