// SPDX-License-Identifier: MIT
// 转换的步骤和寄存器来自 Linux 的 qcom-spmi-adc5.c：选好输入和参数，请求一次转换，等它完成，读结果。
// 只写 0x42 到 0x47 这六个寄存器：它们只影响这一次转换，不改变供电，也不保存到断电以后
#include "PowerLogic.h"
#include "Thermistors.h"

namespace {
constexpr unsigned chip = 4, peripheral = 0x31;       // 设备树 qcom,pm8150l@4 的 vadc@3100
enum Register : uint8_t { status = 0x08, settings = 0x42, selected = 0x44, enable = 0x46, result = 0x50 };
constexpr uint32_t done = 1, requested = 2, fault = 0x80, noResult = 0x8000;
// 依次是 0x42 校准与采样率、0x43 平均、0x44 输入、0x45 稳定时间：按比例校准、840 倍采样、不平均、等 200 微秒。其余各位保持原来的值
constexpr uint32_t ours = 0x0fff077c, chosen = 2u << 24 | (1u << 4 | 2u << 2);
constexpr uint32_t startNow = 0x8080;                 // 0x46 打开转换器，0x47 请求转换
}  // namespace

bool Thermistors::start(Spmi *spmi) {
  pmic = spmi;
  if (!pmic) return failed("no access to the power chip");
  channel = pmic->channel(chip, peripheral);
  if (channel < 0) return failed("no channel to read");
  return writer.open(chip, peripheral) || failed("the converter belongs to another processor");
}

bool Thermistors::read(Input input, uint32_t *microvolts) {
  uint32_t state = 0, before = 0, after = 0, on = 0, code = 0;
  if (!pmic->read(channel, status, 1, &state) || !pmic->read(channel, settings, 4, &before) || !pmic->read(channel, enable, 1, &on)) return failed("cannot read the converter");
  if (state & requested) return failed("another conversion is running");
  if (!writer.write(settings, 4, (before & ~ours) | chosen | static_cast<uint32_t>(input) << 16) || !writer.write(enable, 2, startNow | on)) return failed("cannot start a conversion");
  for (int i = 0; i < 20; i++) {
    IOSleep(1);
    if (!pmic->read(channel, status, 1, &state)) return failed("cannot read the converter");
    if ((state & (done | requested)) == done) break;
  }
  if ((state & (done | requested)) != done || (state & fault)) return failed("the conversion did not finish");
  // 输入还是刚才选的那个，结果才是它的
  if (!pmic->read(channel, result, 2, &code) || !pmic->read(channel, selected, 1, &after) || after != input || code == noResult) return failed("no valid result");
  *microvolts = adc_microvolts(code);
  return true;
}
