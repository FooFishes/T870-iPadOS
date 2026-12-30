// 协处理器固件的装载计划：.mdt 里是 ELF 文件头和签名，每个段在单独的 .bNN 文件里。
// 段的含义见 Linux 的 drivers/soc/qcom/mdt_loader.c。只用 C，在 tests/ 里有电脑上的测试
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { DSP_SEGMENTS = 32 };
struct dsp_segment { uint32_t file, offset, bytes, room; };   // .bNN 的编号、在保留内存里的位置、文件长度、占用长度（多出的部分填零）
struct dsp_image {
  uint32_t count, extent, relocatable;                        // extent 是告诉安全世界的总长度
  struct dsp_segment segments[DSP_SEGMENTS];                  // 按位置从小到大
};
// region 是保留内存的大小。返回 1 表示可以装载
int dsp_image_plan(const uint8_t *mdt, size_t bytes, uint32_t region, struct dsp_image *out);

#ifdef __cplusplus
}
#endif
