// 检查一张 JPEG 是否完整，只看文件结构，不解码画面。与系统无关，测试见 ../tests/jpeg-test.py
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct jpeg {
  uint32_t width, height;
  bool thumbnail;          // Exif 里有缩略图
  bool complete;           // 有画面数据，并以结束标记收尾
};
// 不是 JPEG，或者文件头不完整时返回 false
bool jpeg_check(const uint8_t *data, size_t size, struct jpeg *out);
