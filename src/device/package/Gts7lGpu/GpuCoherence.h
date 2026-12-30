/* SPDX-License-Identifier: MIT */
/* 根据实测结果判断 GPU 的数据访问是否与 CPU 缓存保持一致。只处理数字，测试在电脑上运行 */
#ifndef GTS7L_GPU_COHERENCE_H
#define GTS7L_GPU_COHERENCE_H

/* 一种映射的结果，以缓存行计。GPU 读：CPU 只写进缓存的新值，GPU 读到新的还是内存里旧的；
   GPU 写：CPU 不清缓存能不能看到，清掉缓存以后能不能看到（written，用来确认 GPU 真的写了） */
struct gpu_coherence { unsigned lines, readNew, readOld, writeSeen, written; };

enum gpu_coherence_verdict {
  GPU_COHERENT,       /* 一致的映射全部正确，而且对照组证明这个测试分得出差别 */
  GPU_NOT_COHERENT,   /* 一致的映射有读错的 */
  GPU_UNCLEAR,        /* 对照组没有明显的旧数据，可能是缓存恰好自己写回了，说明不了问题 */
};

/* plain 是不经过缓存的映射，用作对照：两个方向都至少要有十六分之一的旧数据。平板上七十多次启动里最少的一次，
   读有九成、写有两成是旧的；真的不一致时，被测的一组不可能一千多行全部碰巧正确 */
static inline enum gpu_coherence_verdict gpu_coherence_judge(const struct gpu_coherence *plain, const struct gpu_coherence *cached) {
  if (!cached->lines || cached->readNew != cached->lines || cached->writeSeen != cached->lines || cached->written != cached->lines) return GPU_NOT_COHERENT;
  unsigned least = plain->lines / 16;
  if (!least || plain->written != plain->lines || plain->readOld < least || plain->lines - plain->writeSeen < least) return GPU_UNCLEAR;
  return GPU_COHERENT;
}
#endif
