// 板上的温度探头，接在 PM8150L 的模数转换器上。安卓的内核也用同一个转换器，这里是它的替代，两者不会同时运行
#pragma once
#include "Spmi.h"

class Thermistors {
  Spmi *pmic = nullptr;
  SpmiWriter writer;
  int channel = -1;
  const char *failure = "not started";

  bool failed(const char *what) { failure = what; return false; }

public:
  enum Input : uint8_t { Battery = 0x4d, Charger = 0x4f };   // 设备树 battery 节点的 adc-temp 和 adc-chg-temp

  bool start(Spmi *spmi);
  // 转换一次，约 2 毫秒，会睡眠。只能由一个线程使用
  bool read(Input input, uint32_t *microvolts);
  const char *problem() const { return failure; }
  uint32_t answer() const { return pmic ? pmic->refused() : 0; }
};
