// 纯数据处理：上次选择的存放格式，以及在设备树里改 ramdisk 的位置。不访问硬件，在 tests/ 里有电脑上的测试。
// SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// 记录占一个 4096 字节的块，小端 32 位：
//   0 "GTS7DUAL"（8 字节）  8 版本 1  12 本块在磁盘上的块号  16 选择  20 选择按位取反  其余为 0
// 块号写在记录里，放错位置的记录不会被认可，也就不会被改写。src/dualboot/record.sh 按同样的格式建立它
#define RECORD_BLOCK 4096u

// 有效时返回保存的选择（1 安卓，2 iPadOS），否则返回 0。整块都要符合格式：后面有别的内容时不认，免得改写时把它清掉
uint32_t record_read(const uint8_t *block, uint32_t lba);
void record_write(uint8_t *block, uint32_t lba, uint32_t choice);

// /chosen 里的 linux,initrd-start 和 linux,initrd-end：在设备树里的位置、长度和找到时的值
struct initrd { uint8_t *at[2]; uint32_t length[2]; uint64_t value[2]; };
// 两个属性都找到并且长度合适时返回 true。只读，不改设备树
bool fdt_find_initrd(uint8_t *tree, size_t limit, struct initrd *r);
// 改成新的位置，长度不变。写不下时返回 false，不改动。写回 r->value 就恢复原状
bool fdt_set_initrd(const struct initrd *r, uint64_t from, uint64_t to);
// 设备树的总长度，不是设备树时返回 0
uint32_t fdt_size(const uint8_t *tree);
