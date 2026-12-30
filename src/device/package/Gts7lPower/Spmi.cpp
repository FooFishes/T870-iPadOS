#include "Spmi.h"

namespace {
// 设备树 qcom,spmi@c440000 的 core 和 obsrvr，EE 为 0
constexpr uint64_t coreBase = 0xc440000, observerBase = 0xe600000;
constexpr unsigned channels = 512, channelMap = 0x900, stride = 0x80;
enum ChannelRegister : unsigned { command = 0x00, config = 0x04, status = 0x08, readData = 0x18 };
constexpr uint32_t readLong = 1u << 27, statusDone = 1;
}  // namespace

bool Spmi::start() {
  return core.adopt(mapPhysical(coreBase, 0x2000)) && core.read(0) >> 28 == 5 && observer.adopt(mapPhysical(observerBase, stride * channels, 0));
}

int Spmi::channel(unsigned chip, unsigned peripheral) {
  for (unsigned i = 0; i < channels; i++)
    if ((core.read(channelMap + 4 * i) >> 8 & 0xfff) == (chip << 8 | peripheral)) return static_cast<int>(i);
  return -1;
}

bool Spmi::read(int channel, uint8_t offset, unsigned count, uint32_t *value) {
  if (channel < 0 || count < 1 || count > 4) return false;
  const unsigned at = stride * static_cast<unsigned>(channel);
  uint32_t state = 0;
  observer.write(at + config, 0);
  observer.write(at + command, readLong | static_cast<uint32_t>(offset) << 4 | (count - 1));
  for (int i = 0; i < 1000 && !((state = observer.read(at + status)) & statusDone); i++) IODelay(1);
  if (state != statusDone) return false;
  *value = observer.read(at + readData) & (count == 4 ? ~0u : (1u << 8 * count) - 1);
  return true;
}
