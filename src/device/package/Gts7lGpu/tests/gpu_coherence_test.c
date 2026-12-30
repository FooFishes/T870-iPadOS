/* 验证 GpuCoherence.h。编译：gcc -I. tests/gpu_coherence_test.c */
#include "GpuCoherence.h"
#include <stdio.h>

static unsigned checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok && failures++ < 20) printf("失败：%s\n", what); }

int main(void) {
  const struct gpu_coherence good = {1024, 1024, 0, 1024, 1024};
  /* 平板上的实测：对照组分得最清楚和最不清楚的各一次 */
  const struct gpu_coherence clear = {1024, 2, 1022, 0, 1024}, weakest = {1024, 96, 928, 814, 1024};
  check(gpu_coherence_judge(&clear, &good) == GPU_COHERENT && gpu_coherence_judge(&weakest, &good) == GPU_COHERENT, "平板上的结果");
  /* 报告里的情况：两组都读到新值，说明不了问题 */
  check(gpu_coherence_judge(&good, &good) == GPU_UNCLEAR, "对照组没有旧数据");
  const struct gpu_coherence readOnly = {1024, 0, 1024, 1024, 1024}, writeOnly = {1024, 1024, 0, 0, 1024}, few = {1024, 1000, 24, 1000, 1024}, lost = {1024, 0, 1024, 0, 1000};
  check(gpu_coherence_judge(&readOnly, &good) == GPU_UNCLEAR && gpu_coherence_judge(&writeOnly, &good) == GPU_UNCLEAR, "只有一个方向分得出");
  check(gpu_coherence_judge(&few, &good) == GPU_UNCLEAR && gpu_coherence_judge(&lost, &good) == GPU_UNCLEAR, "旧数据太少，或者 GPU 没有写进去");
  for (unsigned i = 0; i < 4; i++) {
    struct gpu_coherence bad = good;
    if (i == 0) bad.readNew--; else if (i == 1) bad.writeSeen--; else if (i == 2) bad.written--; else bad.lines = 0;
    check(gpu_coherence_judge(&clear, &bad) == GPU_NOT_COHERENT && gpu_coherence_judge(&good, &bad) == GPU_NOT_COHERENT, "错一行就不用");
  }
  const struct gpu_coherence empty = {0, 0, 0, 0, 0};
  check(gpu_coherence_judge(&empty, &good) == GPU_UNCLEAR, "对照组没有结果");
  printf("%s：%u 项检查，%u 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
