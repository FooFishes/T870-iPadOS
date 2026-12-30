// SPDX-License-Identifier: MIT
// 屏幕颜色校正用的曲线和矩阵，编译时算好，内核里不做浮点运算。
//
// iPadOS 按 sRGB 画图，这块面板的颜色范围接近 P3。直接送过去，每种颜色都比原来更浓，肤色和紫色尤其明显。
// 显示控制器可以在送出前换算：先把数值还原成光的强度（256 项，12 位），乘一个矩阵，再变回数值（1024 项，10 位）。
#pragma once
#include <stdint.h>

namespace color {
// 乘出来的每一行是一种输出颜色，三列是输入的红、绿、蓝，32768 表示 1。每行加起来正好是 1，白色和灰色不变。
// 数值按平板原厂的 sRGB 颜色表拟合，与它平均相差 0.4 级（共 255 级）；和标准的 sRGB 到 P3 的换算也只差百分之一
constexpr uint32_t one = 32768;
constexpr uint32_t matrix[3][3] = {{27247, 5521, 0}, {1147, 31621, 0}, {675, 2324, 29769}};

constexpr double power(double x, unsigned n) { double r = 1; for (; n; n >>= 1, x *= x) if (n & 1) r *= x; return r; }

// v 的 n 次方根。guess 不小于结果时，牛顿法从上方单调逼近
constexpr double root(double v, unsigned n, double guess) {
  if (v <= 0) return 0;
  for (unsigned i = 0; i < 40; i++) {
    const double p = power(guess, n - 1), next = guess - (guess * p - v) / (n * p);
    if (guess - next < 1e-9) return next;
    guess = next;
  }
  return guess;
}

struct Tables { uint16_t toLight[256], fromLight[1024]; };

constexpr Tables make() {
  Tables t = {};
  double near = 1;
  for (unsigned i = 256; i--;) {                       // ((x + 0.055) / 1.055) 的 2.4 次方
    const double x = i / 255.0, base = (x + 0.055) / 1.055;
    double light = x / 12.92;
    if (x > 0.04045) { near = root(base * base, 5, near); light = base * base * near; }
    t.toLight[i] = static_cast<uint16_t>(light * 4095 + 0.5);
  }
  near = 1;
  for (unsigned i = 1024; i--;) {                      // 1.055 乘 x 的 1/2.4 次方，减 0.055
    const double x = i / 1023.0;
    double value = 12.92 * x;
    if (x > 0.0031308) { near = root(power(x, 5), 12, near); value = 1.055 * near - 0.055; }
    t.fromLight[i] = static_cast<uint16_t>(value * 1023 + 0.5);
  }
  return t;
}
}  // namespace color
