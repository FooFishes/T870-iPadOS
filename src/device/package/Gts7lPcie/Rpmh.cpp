#include "Rpmh.h"

namespace {
// 设备树 rsc@18200000：应用处理器用 2 号驱动，请求组从 0xd00 开始，每组 0x2a0，0 号和 1 号组用于立刻生效的请求
constexpr uint64_t setsBase = 0x18220000, databaseBase = 0x80860000;
constexpr unsigned firstSet = 0xd00, setStride = 0x2a0;
enum SetRegister : unsigned { interruptClear = 0x08, waitForCompletion = 0x10, control = 0x14, status = 0x18, enable = 0x1c, commands = 0x30 };
enum CommandRegister : unsigned { message = 0x00, address = 0x04, data = 0x08, state = 0x0c, response = 0x10, commandStride = 0x14 };
constexpr uint32_t modeEnable = 1u << 16, trigger = 1u << 24, needResponse = 1u << 8, isWrite = 1u << 16, completed = 1u << 16;

bool busy;
struct Turn {
  Turn() { while (__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE)) IOSleep(1); }
  ~Turn() { __atomic_clear(&busy, __ATOMIC_RELEASE); }
};
}  // namespace

bool Rpmh::start() {
  if (database) return true;
  Registers source;
  if ((!sets.base && !sets.adopt(mapPhysical(setsBase, 0x2000, 0))) || !source.adopt(mapPhysical(databaseBase, databaseSize))) return false;
  database = static_cast<uint8_t *>(IOMallocData(databaseSize));
  for (unsigned at = 0; database && at < databaseSize; at += 4) *reinterpret_cast<uint32_t *>(database + at) = source.read(at);
  source.release();
  return database != nullptr;
}

bool Rpmh::send(const RpmhCommand *list, unsigned count, bool writing) {
  if (!sets.base || !count || count > most) return false;
  const unsigned base = firstSet + setStride * group;
  auto set = [this, base](unsigned offset, uint32_t value) { sets.write(base + offset, value); };
  auto get = [this, base](unsigned offset) { return sets.read(base + offset); };
  for (int i = 0; i < 1000 && !get(status); i++) IODelay(10);
  if (!get(status)) return false;
  // 先撤掉触发，再撤掉模式，硬件要求分两步
  auto stop = [&] {
    set(control, get(control) & ~trigger);
    set(control, get(control) & ~modeEnable);
    set(enable, 0);
    sets.write(firstSet + interruptClear, 1u << group);   // 各组共用，每组一位
  };
  stop();
  const uint32_t all = (1u << count) - 1;
  for (unsigned i = 0; i < count; i++) {
    const unsigned at = commands + i * commandStride;
    set(at + message, 8 | needResponse | (writing ? isWrite : 0));
    set(at + address, list[i].address);
    set(at + data, list[i].value);
  }
  set(waitForCompletion, all);
  set(enable, all);
  set(control, modeEnable);
  set(control, modeEnable | trigger);
  uint32_t done = 0;
  for (int wait = 0; wait < 5000 && done != all; wait++) {
    IODelay(10);
    for (unsigned i = 0; i < count; i++)
      if (get(commands + i * commandStride + state) & completed) done |= 1u << i;
  }
  return stop(), done == all;
}

bool Rpmh::write(const RpmhCommand *list, unsigned count) {
  Turn turn;
  return send(list, count, true);
}

bool Rpmh::read(uint32_t address, uint32_t *value) {
  Turn turn;
  const RpmhCommand command = {address, 0};
  if (!send(&command, 1, false)) return false;
  *value = sets.read(firstSet + setStride * group + commands + response);
  return true;
}
