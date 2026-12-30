// 电源键和音量键。经 SPMI 仲裁器 v5 的观察通道读电源芯片，只读，不影响其他使用者。
// 通道和寄存器与 src/device/package/Gts7lPower 相同，那边已经在真机上确认过：
//   PM8150 的 PON（外设 0x08）实时状态 0x10：0 位电源键，1 位音量下
//   PM8150L 的 3 号引脚（外设 0xc2）状态 0x08：0 位是电平，按下音量上时为 0
// SPDX-License-Identifier: MIT
#include "Hardware.h"
#include "Menu.h"
#include "Stage.h"

// 设备树 qcom,spmi@c440000 的 core 和 obsrvr
#define ARB_VERSION 0x0C440000
#define ARB_APID_MAP 0x0C440900
#define ARB_OBSERVER 0x0E600000
#define ARB_CHANNELS 512
enum { CH_COMMAND = 0x00, CH_CONFIG = 0x04, CH_STATUS = 0x08, CH_READ_DATA = 0x18 };

static int power = -1, pins = -1;

static int channel(unsigned chip, unsigned peripheral) {
  for (int i = 0; i < ARB_CHANNELS; i++)
    if ((read32(ARB_APID_MAP + 4u * (unsigned)i) >> 8 & 0xfff) == (chip << 8 | peripheral)) return i;
  return -1;
}

static bool read_byte(int number, uint8_t offset, uint8_t *value) {
  const uintptr_t base = ARB_OBSERVER + 0x80u * (unsigned)number;
  uint32_t state = 0;
  write32(base + CH_CONFIG, 0);
  write32(base + CH_COMMAND, 1u << 27 | (uint32_t)offset << 4);   // 扩展长读，一个字节
  for (int i = 0; i < 1000 && !((state = read32(base + CH_STATUS)) & 1); i++) delay_us(1);
  if (state != 1) return false;
  *value = (uint8_t)read32(base + CH_READ_DATA);
  return true;
}

bool keys_start(void) {
  const uint32_t version = read32(ARB_VERSION);
  if (version >> 28 == 5) {
    power = channel(0, 0x08);
    pins = channel(4, 0xc2);
  }
  LOG("keys: spmi %x channels %x %x", version, (uint32_t)power, (uint32_t)pins);
  return power >= 0 && pins >= 0;
}

bool keys_read(uint8_t *pressed) {
  uint8_t state, up;
  if (power < 0 || pins < 0 || !read_byte(power, 0x10, &state) || !read_byte(pins, 0x08, &up)) return false;
  *pressed = (uint8_t)((state & 1 ? BUTTON_POWER : 0) | (state & 2 ? BUTTON_DOWN : 0) | (up & 1 ? 0 : BUTTON_UP));
  return true;
}
