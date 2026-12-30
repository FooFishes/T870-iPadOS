// SPDX-License-Identifier: MIT
// 让显示控制器（DPU）在送出画面前换算颜色，原理见 ColorTables.h。
//
// 左右两半屏幕各有一个颜色单元（DSPP），引导程序没有使用它们。和预期不同就不动。设置在下一次刷新时一起生效。
//
// 启动参数 gts7l-color=0 关闭
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include "ColorTables.h"

#define LOG(format, ...) IOLog("Gts7lColor: " format "\n", ##__VA_ARGS__)

extern "C" void gts7l_color_start(volatile uint32_t *controller, uint32_t path);

namespace {
constexpr color::Tables tables = color::make();

constexpr uint32_t units[] = {0x54000, 0x56000}, unitFlush = 1u << 13 | 1u << 14;
constexpr uint32_t pathFlush = 0x18;
constexpr uint32_t toLight = 0x0, light = 0x300;                 // 开关在各单元里，表在公共区，每种颜色一个寄存器
constexpr uint32_t onlyTheseUnits = 0xcu << 28, restart = 1u << 25;   // 高四位是不写入的单元
constexpr uint32_t mix = 0x1700, mixInputs = 0x10, mixEnd = 0x88;     // 每个输入颜色三个寄存器，依次用于输出的红、绿、蓝
constexpr uint32_t fromLight = 0x17c0, fromLightSwap = 0x1c;     // 每种颜色两个寄存器：数据、序号
constexpr uint32_t adjust = 0x800, gamut = 0x1000;               // 另外两种调整，这里不用

volatile uint32_t *dpu;
uint32_t read(uint32_t at) { return dpu[at / 4]; }
void write(uint32_t at, uint32_t value) { dpu[at / 4] = value; __asm__ volatile("dsb sy" ::: "memory"); }

void prepare(uint32_t unit) {
  for (uint32_t at = mix + 4; at < mix + mixEnd; at += 4) write(unit + at, 0);
  for (uint32_t out = 0; out < 3; out++)
    for (uint32_t in = 0; in < 3; in++) write(unit + mix + mixInputs + in * 12 + out * 4, color::matrix[out][in]);
  for (uint32_t c = 0; c < 3; c++) write(unit + fromLight + 8 + c * 8, 0);
  for (uint32_t i = 0; i < 1024; i += 2)
    for (uint32_t c = 0; c < 3; c++) write(unit + fromLight + 4 + c * 8, tables.fromLight[i] | static_cast<uint32_t>(tables.fromLight[i + 1]) << 16);
  write(unit + fromLight + fromLightSwap, 1);
}
}  // namespace

extern "C" void gts7l_color_start(volatile uint32_t *controller, uint32_t path) {
  uint32_t wanted = 1;
  PE_parse_boot_argn("gts7l-color", &wanted, sizeof(wanted));
  dpu = controller;
  bool unused = true;
  for (const uint32_t unit : units) {
    LOG("unit %x: to light %x, adjust %x, gamut %x, mix %x, from light %x", unit, read(unit + toLight), read(unit + adjust), read(unit + gamut),
        read(unit + mix), read(unit + fromLight));
    if ((read(unit + toLight) | read(unit + adjust) | read(unit + gamut) | read(unit + mix) | read(unit + fromLight)) & 1) unused = false;
  }
  if (!wanted || !unused || read(path + pathFlush)) return LOG("left as it is");

  for (uint32_t c = 0; c < 3; c++)
    for (uint32_t i = 0; i < 256; i++) write(light + c * 4, tables.toLight[i] | onlyTheseUnits | (i ? 0 : restart));
  for (const uint32_t unit : units) prepare(unit);
  for (const uint32_t unit : units) {
    write(unit + toLight, 1);
    write(unit + mix, 1);
    write(unit + fromLight, 1);
  }
  write(path + pathFlush, unitFlush);
  unsigned waited = 0;
  while (read(path + pathFlush) & unitFlush && ++waited < 50) IOSleep(1);
  bool kept = true;
  for (const uint32_t unit : units)
    for (uint32_t out = 0; out < 3; out++)
      for (uint32_t in = 0; in < 3; in++) kept &= read(unit + mix + mixInputs + in * 12 + out * 4) == color::matrix[out][in];
  LOG("%s after %u ms, matrix %s; unit %x: %x %x %x", waited < 50 ? "in use" : "did NOT take effect", waited, kept ? "reads back" : "reads back DIFFERENT",
      units[0], read(units[0] + toLight), read(units[0] + mix), read(units[0] + fromLight));
}
