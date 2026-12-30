// 编译：gcc -Wall -Wextra -Werror -fsanitize=address,undefined -I.. pcie_logic_test.c ../PcieLogic.c
#include "PcieLogic.h"
#include <stdio.h>
#include <string.h>

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("%d: %s\n", __LINE__, #x); } } while (0)

static uint8_t db[400];
static void half(unsigned at, unsigned value) { db[at] = (uint8_t)value; db[at + 1] = (uint8_t)(value >> 8); }
static void word(unsigned at, uint32_t value) { half(at, value & 0xffff); half(at + 2, value >> 16); }

static void entry(unsigned at, const char *name, uint32_t address, unsigned length, unsigned offset) {
  memcpy(db + at, name, strlen(name));
  word(at + 16, address); half(at + 20, length); half(at + 22, offset);
}

// 建立链路的尝试。good 是第几次成功，0 表示一直失败
static unsigned good, tries, rested, rests, impossible;
static enum pcie_result attempt(unsigned number) {
  CHECK(number == ++tries && rests == tries - 1);                                  // 每次失败以后都要等一段时间
  return impossible ? PCIE_IMPOSSIBLE : tries == good ? PCIE_READY : PCIE_FAILED;
}
static void rest(unsigned milliseconds) { CHECK(milliseconds >= 1000); rested += milliseconds; rests++; }
static int persist(unsigned succeeds) { good = succeeds; tries = rested = rests = 0; return pcie_persist(attempt, rest); }

static void retries(void) {
  CHECK(persist(1) && tries == 1 && !rested);                                      // 正常情况不多等
  CHECK(persist(2) && tries == 2);                                                 // 第一次失败后能恢复
  CHECK(persist(PCIE_TRIES) && tries == PCIE_TRIES);
  CHECK(!persist(0) && tries == PCIE_TRIES && rested <= 10000);                    // 次数和时间都有限，最后一次失败后不再等
  impossible = 1;
  CHECK(!persist(0) && tries == 1 && !rested);
  impossible = 0;
}

int main(void) {
  struct command_entry e;
  retries();
  CHECK(!command_db_find(db, sizeof(db), "SN6", &e));                              // 没有标记
  word(4, 0x0c0330db);
  CHECK(!command_db_find(db, sizeof(db), "SN6", &e));                              // 空的
  half(8, 4); half(10, 0); half(12, 100); half(14, 2);                             // 第一类：两项，参数从 100 开始
  half(24, 5); half(26, 48); half(28, 120); half(30, 1);                           // 第二类：一项
  entry(144, "smpa6", 0x30800, 0, 0);
  entry(168, "smpa5", 0x30700, 0, 0);
  entry(192, "SN6", 0x50010, 8, 4);
  word(144 + 124, 1000000); half(144 + 128, 16);
  CHECK(command_db_find(db, sizeof(db), "smpa5", &e) && e.address == 0x30700 && e.length == 0);
  CHECK(command_db_find(db, sizeof(db), "SN6", &e) && e.address == 0x50010 && e.length == 8);
  CHECK(!command_db_find(db, sizeof(db), "SN", &e) && !command_db_find(db, sizeof(db), "smpa55", &e));
  CHECK(!command_db_find(db, sizeof(db), "toolongname", &e) && !command_db_find(db, 200, "SN6", &e));
  CHECK(!command_db_find(db, 100, "SN6", &e));

  CHECK(command_db_find(db, sizeof(db), "SN6", &e));
  CHECK(bus_vote(&e, 8, 500, 800) == (0x60000000u | 1u << 14 | 1));                // 不足一个单位也要投
  CHECK(bus_vote(&e, 8, 500000, 800000) == (0x60000000u | 1000u << 14 | 1600));
  CHECK(bus_vote(&e, 8, 500000, 80000000) == (0x60000000u | 1000u << 14 | 0x3fff));
  CHECK(bus_vote(&e, 0, 1, 1) == 0);
  e.length = 4;
  CHECK(bus_vote(&e, 8, 1, 1) == 0);

  CHECK(config_target(1, 0, 0) == 0x01000000 && config_target(2, 3, 1) == 0x02190000);
  CHECK(pcie_phy_setup_count == 99 && pcie_phy_setup[0].offset == 0x840 && pcie_phy_setup[98].offset == 0x844);
  for (unsigned i = 0; i < pcie_phy_setup_count; i++) CHECK(pcie_phy_setup[i].offset % 4 == 0 && pcie_phy_setup[i].offset < 0x1000);
  printf("%d 项检查，%d 项失败\n", checks, failures);
  return failures != 0;
}
