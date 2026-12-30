// 寄存器来自 Linux 的 i2c-qcom-cci.c（v6.12），时间参数是设备树 qcom,i2c_fast_mode 的（400 kHz，时钟 37.5 MHz）
#include "Cci.h"
#include "CameraLogic.h"

namespace {
constexpr uint64_t base[2] = {0xac4f000, 0xac50000};
enum CciRegister : unsigned { version = 0x000, reset = 0x004, start = 0x008, clearCommand = 0xc00, mask = 0xc04, clear = 0xc08, status = 0xc0c };
constexpr uint32_t resetAll = 0x0f73f3f7, resetDone = 1u << 24;
constexpr uint32_t errors[2] = {0x18000ee6, 0x60ee6000};                // 每一路的错误，包括对方没有应答
constexpr uint32_t completions = 0x07111111;                            // 读完、两个队列的报告、复位完成、停止完成
constexpr uint32_t everything = completions | errors[0] | errors[1];    // 状态位只有在这里允许之后才会出现
static_assert(everything == 0x7fff7ff7);
constexpr unsigned master(unsigned m, unsigned offset) { return offset + 0x100 * m; }
constexpr unsigned queue(unsigned m, unsigned q, unsigned offset) { return offset + 0x200 * m + 0x100 * q; }
enum { bitClock = 0x100, readData = 0x118, readLevel = 0x11c, execute = 0x300, waiting = 0x304, load = 0x310 };

Registers cci[2];

uint32_t take(const Registers &r) {                    // 读出并清掉已经发生的事件
  const uint32_t seen = r.read(status);
  if (seen) { r.write(clear, seen); r.write(clearCommand, 1); }
  return seen;
}

bool resetController(unsigned i) {
  const Registers &r = cci[i];
  r.write(mask, everything);
  take(r);
  r.write(reset, resetAll);
  bool done = false;
  for (int wait = 0; wait < 1000 && !done; wait++) { done = take(r) & resetDone; if (!done) IODelay(10); }
  r.write(mask, everything);                           // Linux 在复位之后才写。复位会不会清掉它没有写明，所以前后各写一次
  constexpr uint32_t timing[] = {0x26u << 16 | 0x38, 0x28u << 16 | 0x28, 0x16u << 16 | 0x23, 0x3e, 6u << 4 | 3};
  for (unsigned m = 0; m < 2; m++)
    for (unsigned at = 0; at < 5; at++) r.write(master(m, bitClock) + 4 * at, timing[at]);
  return done;
}

// 执行一条命令。最长 14 个字节，400 kHz 时不到 0.5 毫秒
bool run(const sensor &s, unsigned q, const uint32_t *words, unsigned count, uint32_t wanted, uint32_t *seen) {
  const Registers &r = cci[s.controller];
  if (!r.base) return false;
  take(r);
  for (unsigned i = 0; i < count; i++) r.write(queue(s.master, q, load), words[i]);
  r.write(queue(s.master, q, execute), r.read(queue(s.master, q, waiting)));
  r.write(start, 1u << (2 * s.master + q));
  *seen = 0;
  for (int wait = 0; wait < 2000 && !(*seen & (wanted | errors[s.master])); wait++) { *seen |= take(r); if (!(*seen & wanted)) IODelay(5); }
  if ((*seen & wanted) && !(*seen & errors[s.master])) return true;
  resetController(s.controller);                       // 出错后队列里可能还有剩余的命令
  return false;
}
bool send(const sensor &s, uint16_t address, uint16_t value, unsigned bytes, uint32_t *seen) {
  uint32_t words[CCI_WORDS];
  return run(s, 0, words, cci_write(s.slave, address, value, bytes, words), 1u << (12 * s.master + 4), seen);
}
}  // namespace

bool cci_open() {
  bool ok = true;
  for (unsigned i = 0; i < 2; i++) {
    if (!cci[i].base && !cci[i].adopt(mapPhysical(base[i], 0x1000, 0))) return false;
    const bool done = resetController(i);
    LOG("cci%u: version %08x, reset %s", i, cci[i].read(version), done ? "done" : "NOT confirmed");
    ok &= done;
  }
  return ok;
}
void cci_close() { for (Registers &r : cci) r.release(); }

bool sensor_read(const sensor &s, uint16_t address, unsigned bytes, uint16_t *value) {
  uint32_t words[CCI_WORDS], seen = 0;
  if (!send(s, address, 0, 0, &seen) || !run(s, 1, words, cci_read(s.slave, bytes, words), 1u << (12 * s.master), &seen)) {
    LOG("%s: read of %04x failed, status %08x", s.name, address, seen);
    return false;
  }
  const Registers &r = cci[s.controller];
  const uint32_t level = r.read(master(s.master, readLevel));
  *value = cci_value(r.read(master(s.master, readData)), bytes);
  for (uint32_t i = 1; i < level && i < 16; i++) r.read(master(s.master, readData));
  return true;
}

bool sensor_write_register(const sensor &s, uint16_t address, uint16_t value, unsigned bytes) {
  uint32_t seen = 0;
  if (send(s, address, value, bytes, &seen)) return true;
  LOG("%s: write of %04x failed, status %08x", s.name, address, seen);
  return false;
}

bool sensor_write_table(const sensor &s, const sensor_write *table, unsigned count) {
  for (unsigned i = 0; i < count; i++) {
    if (!sensor_write_register(s, table[i].address, table[i].value, table[i].bytes)) return false;
    if (table[i].delay_ms) IOSleep(table[i].delay_ms);
  }
  return true;
}
