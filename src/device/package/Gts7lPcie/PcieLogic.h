// PCIe 驱动里不接触硬件的部分：命令数据库的查找、总线投票的计算、PHY 的初始化表。在 tests/ 里有电脑上的测试
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// 命令数据库由 AOP 放在内存里，把供电和总线的名字对应到 RPMh 地址，附带各自的参数
struct command_entry { uint32_t address, length; const uint8_t *data; };
int command_db_find(const uint8_t *db, uint32_t size, const char *name, struct command_entry *found);

// 给一段总线投票。bytes 是这段总线的宽度（字节），带宽单位 KB/s；参数不完整时返回 0
uint32_t bus_vote(const struct command_entry *entry, uint32_t bytes, uint32_t average, uint32_t peak);

// 配置空间窗口指向的设备
uint32_t config_target(unsigned bus, unsigned device, unsigned function);

// 反复调用 attempt 直到成功、不可能成功，或者用完次数，每次失败后用 rest 等一段时间。成功返回 1
enum pcie_result { PCIE_FAILED, PCIE_READY, PCIE_IMPOSSIBLE };
enum { PCIE_TRIES = 3 };
int pcie_persist(enum pcie_result (*attempt)(unsigned number), void (*rest)(unsigned milliseconds));

struct phy_write { uint16_t offset; uint8_t value; };
extern const struct phy_write pcie_phy_setup[];
extern const unsigned pcie_phy_setup_count;

#ifdef __cplusplus
}
#endif
