// 验证 ColorTables.h。编译：g++ -std=c++17 -I. tests/color_tables_test.cpp
#include "ColorTables.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>

static unsigned checks, failures;
static void check(bool ok, const char *what, unsigned at) { checks++; if (!ok && failures++ < 20) printf("失败：%s %u\n", what, at); }
static double toLight(double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); }
static double fromLight(double v) { return v <= 0.0031308 ? v * 12.92 : 1.055 * std::pow(v, 1 / 2.4) - 0.055; }

int main() {
  static constexpr color::Tables t = color::make();
  for (unsigned i = 0; i < 256; i++) {
    check(t.toLight[i] == static_cast<unsigned>(toLight(i / 255.0) * 4095 + 0.5), "还原成光的强度", i);
    check(!i || t.toLight[i] > t.toLight[i - 1] || i < 4, "递增", i);
  }
  for (unsigned i = 0; i < 1024; i++) {
    check(t.fromLight[i] == static_cast<unsigned>(fromLight(i / 1023.0) * 1023 + 0.5), "变回数值", i);
    check(!i || t.fromLight[i] >= t.fromLight[i - 1], "递增", i);
  }
  check(t.toLight[0] == 0 && t.toLight[255] == 4095 && t.fromLight[0] == 0 && t.fromLight[1023] == 1023, "两端", 0);
  // 标准的 sRGB 到 Display P3
  const double p3[3][3] = {{0.8225, 0.1774, 0}, {0.0332, 0.9669, 0}, {0.0171, 0.0724, 0.9108}};
  for (unsigned out = 0; out < 3; out++) {
    uint32_t sum = 0;
    for (unsigned in = 0; in < 3; in++) {
      sum += color::matrix[out][in];
      check(std::fabs(color::matrix[out][in] / double(color::one) - p3[out][in]) < 0.011, "接近标准换算", out * 3 + in);
    }
    check(sum == color::one, "白色不变", out);
  }
  printf("颜色曲线和矩阵：%u 项，失败 %u 项\n", checks, failures);
  return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
