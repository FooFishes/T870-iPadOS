// 向 RPMh（独立的供电管理硬件）提请求：给某一路供电设电压、开关，给某一段总线投票，或者读回当前值
#pragma once
#include "../Common/Registers.h"
#include "PcieLogic.h"

struct RpmhCommand { uint32_t address, value; };

class Rpmh {
public:
  static constexpr unsigned most = 16;
  bool start();
  bool find(const char *name, struct command_entry *entry) const { return database && command_db_find(database, databaseSize, name, entry); }
  // 按顺序执行，前一条完成后才开始下一条。全部得到确认才算成功
  bool write(const RpmhCommand *commands, unsigned count) { return send(commands, count, true); }
  bool read(uint32_t address, uint32_t *value);
private:
  static constexpr unsigned databaseSize = 0x20000;
  bool send(const RpmhCommand *commands, unsigned count, bool writing);
  Registers sets;
  uint8_t *database = nullptr;
};
