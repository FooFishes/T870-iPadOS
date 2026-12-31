#include "Spmi.h"

namespace {
// 设备树 qcom,spmi@c440000 的 core、obsrvr、cnfg 和 chnls，EE 为 0
constexpr uint64_t coreBase = 0xc440000, observerBase = 0xe600000, ownerBase = 0xc408000, writeBase = 0xc600000;
constexpr unsigned channels = 512, channelMap = 0x900, ownerMap = 0x2700, stride = 0x80, writeStride = 0x10000;
enum ChannelRegister : unsigned { command = 0x00, config = 0x04, status = 0x08, writeData = 0x10, readData = 0x18 };
constexpr uint32_t readLong = 1u << 27, statusDone = 1;

bool serves(const Registers &core, unsigned channel, unsigned chip, unsigned peripheral) {
  return (core.read(channelMap + 4 * channel) >> 8 & 0xfff) == (chip << 8 | peripheral);
}
// 仲裁器的答复：最低位表示处理完了，同时有别的位说明没有做成；0 是一直没有答复
uint32_t answer(const Registers &port, unsigned at) {
  uint32_t state = 0;
  for (int i = 0; i < 1000 && !((state = port.read(at + status)) & statusDone); i++) IODelay(1);
  return state & statusDone ? state : 0;
}
}  // namespace

bool Spmi::start() {
  return core.adopt(mapPhysical(coreBase, 0x2000)) && core.read(0) >> 28 == 5 && observer.adopt(mapPhysical(observerBase, stride * channels, 0));
}

int Spmi::channel(unsigned chip, unsigned peripheral) {
  for (unsigned i = 0; i < channels; i++) if (serves(core, i, chip, peripheral)) return static_cast<int>(i);
  return -1;
}

bool Spmi::read(int channel, uint8_t offset, unsigned count, uint32_t *value) {
  if (channel < 0 || count < 1 || count > 4) return false;
  const unsigned at = stride * static_cast<unsigned>(channel);
  observer.write(at + config, 0);
  // 总线由几个处理器共用，请求偶尔会被挤掉。读取可以重来；没有答复时不重来，上一个请求可能还在排队
  uint32_t state = 0;
  for (int tries = 0; tries < 3; tries++) {
    observer.write(at + command, readLong | static_cast<uint32_t>(offset) << 4 | (count - 1));
    if ((state = answer(observer, at)) == statusDone || !state) break;
  }
  if (state != statusDone) { __atomic_store_n(&refusal, state, __ATOMIC_RELAXED); return false; }
  *value = observer.read(at + readData) & (count == 4 ? ~0u : (1u << 8 * count) - 1);
  return true;
}

bool SpmiWriter::open(unsigned chip, unsigned peripheral) {
  Registers core, owners;
  bool found = false;
  if (core.adopt(mapPhysical(coreBase, 0x2000)) && owners.adopt(mapPhysical(ownerBase, 0x4000)))
    for (unsigned i = 0; i < channels && !found; i++)
      if (serves(core, i, chip, peripheral) && (owners.read(ownerMap + 4 * i) & 7) == 0)
        found = port.adopt(mapPhysical(writeBase + writeStride * static_cast<uint64_t>(i), 0x4000, 0));
  core.release();
  owners.release();
  return found;
}

bool SpmiWriter::write(uint8_t offset, unsigned count, uint32_t value) {
  if (count < 1 || count > 4) return false;
  port.write(config, 0);
  port.write(writeData, value);
  port.write(command, static_cast<uint32_t>(offset) << 4 | (count - 1));
  return answer(port, 0) == statusDone;
}
