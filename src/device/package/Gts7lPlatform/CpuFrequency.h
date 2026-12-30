// 频率域的寄存器访问，给 Performance.cpp 用。0 到 2 是处理器（0-3、4-6、7 号核心），3 是三级缓存
#pragma once
#include <stdint.h>

enum : unsigned { cacheDomain = 3, frequencyDomains = 4 };

unsigned cpufreqMode();                                      // gts7l-cpufreq 去掉模拟部分，1 到 6
bool cpufreqSimulated();                                     // 不碰硬件，档位只记在内存里
unsigned cpufreqTable(unsigned domain, uint16_t *mhz);       // 填写频率表，返回行数；没有接管这个域时返回 0
void cpufreqRequest(unsigned domain, unsigned row);          // 可以在中断里调用
unsigned cpufreqRunning(unsigned domain);                    // 硬件报告的当前频率，MHz。只在线程里调用
void cpufreqMemorySpeed(uint64_t *cache, uint64_t *memory);   // 读 1 MiB 和 32 MiB 时平均每次的皮秒数，约用 0.2 秒，期间这个核心一直忙
void cpufreqExamine();                                       // 接手之前记录电压、换档需要的时间和最低档的实测频率
