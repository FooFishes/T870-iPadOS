// SPDX-License-Identifier: MIT
// 处理器频率。三个频率域（4 个 A55、3 个 A77、1 个高频 A77）各有一组 EPSS 寄存器，
// 里面有厂商固件写好的频率表；写入表中的序号后，由硬件同时调整频率和电压，过热时也由硬件自行降频。
// 引导程序把频率停在哪一档，系统就一直用哪一档，因为 iPadOS 没有这颗芯片的调频驱动。
// 所有核心共用的三级缓存有自己的一组，格式相同；它停在低档时，核心再快也要等数据。
//
// 启动参数
//   gts7l-cpufreq=1  只记录频率表、当前档位和实测频率
//   gts7l-cpufreq=2  另外把每个核心域切到最高一档
//   gts7l-cpufreq=3  三级缓存也切到最高一档，并测量切换前后读取数据的延迟
//   gts7l-cpufreq=4  启动时与 3 相同，所有核心运行后改为处理器跟随负载，见 Performance.cpp
//   gts7l-cpufreq=5  三级缓存也跟随
//   gts7l-cpufreq=6  内存带宽也跟随，需要 gts7l-memory-bus=1
//   gts7l-cpufreq=14 到 16  与 4 到 6 相同，但用平板的频率表模拟，不碰硬件。模拟器只能用这几个
#include "../Common/Registers.h"
#include "CpuFrequency.h"
#include <pexpert/pexpert.h>

extern "C" unsigned int cpu_broadcast_xcall_simple (boolean_t self, void (*function)(void *), void *argument);
extern "C" int cpu_number (void);

namespace {
struct Domain { uint32_t Address, FirstCpu, Cpus; };
constexpr Domain  mDomains[] = { { 0x18591000, 0, 4 }, { 0x18592000, 4, 3 }, { 0x18593000, 7, 1 } };
constexpr uint32_t mCacheAddress = 0x18590000;  // 三级缓存，Linux 的 sm8250-epss-l3
// 电压表的位置和格式来自 Linux 的 qcom-cpufreq-hw.c：每行 4 字节，低 12 位是毫伏
enum : unsigned { State = 0x20, Control = 0xb0, Table = 0x100, Voltage = 0x200, Request = 0x320, Rows = 40 };

unsigned  mMode;
unsigned  mMeasured[8];  // MHz
unsigned  mLast[4];      // 各域的最高一档，0 表示没有接管。最后一个是三级缓存
Registers mRegisters[4];
unsigned  mSimulated[4]; // 模拟时的档位

// 频率表的一行：[31:30] 为 0 时固定用 300 MHz，否则是 19.2 MHz 的倍数
unsigned Megahertz (uint32_t row) { return (row >> 30) == 0 ? 300 : (row & 0xff) * 192 / 10; }

// 每条加法依赖上一条，正好一个周期。运行时中断是关着的，300 MHz 时约 3 毫秒
void Measure (void *)
{
  uint64_t  loops = 125000, value = 0;
  uint64_t  start = __builtin_arm_rsr64 ("CNTVCT_EL0");
  __asm__ volatile ("isb\n1:\n"
                    "add %1, %1, #1\n add %1, %1, #1\n add %1, %1, #1\n add %1, %1, #1\n"
                    "add %1, %1, #1\n add %1, %1, #1\n add %1, %1, #1\n add %1, %1, #1\n"
                    "subs %0, %0, #1\n b.ne 1b\n isb\n" : "+r" (loops), "+r" (value) : : "cc");
  uint64_t  ticks = __builtin_arm_rsr64 ("CNTVCT_EL0") - start;
  int       cpu = cpu_number ();
  if ((cpu >= 0) && (cpu < 8) && (ticks != 0)) {
    mMeasured[cpu] = static_cast<unsigned>(value * (__builtin_arm_rsr64 ("CNTFRQ_EL0") / 1000) / ticks / 1000);
  }
}

void LogDomain (const Domain &domain)
{
  Registers  registers;
  if (!registers.adopt (mapPhysical (domain.Address, 0x1000, 0))) {
    IOLog ("Gts7lCpuFrequency: cannot map %x\n", domain.Address);
    return;
  }
  // 表的末尾重复最后一行
  unsigned  last = 0;
  while ((last + 1 < Rows) && (Megahertz (registers.read (Table + 4 * (last + 1))) > Megahertz (registers.read (Table + 4 * last)))) { last++; }
  uint32_t  state = registers.read (State), request = registers.read (Request);
  IOLog ("Gts7lCpuFrequency: cpu %u-%u, enable %x control %x, state %x = %u MHz, request %u, %u rows %u to %u MHz\n", domain.FirstCpu,
         domain.FirstCpu + domain.Cpus - 1, registers.read (0), registers.read (Control), state, (state & 0xff) * 192 / 10, request, last + 1,
         Megahertz (registers.read (Table)), Megahertz (registers.read (Table + 4 * last)));
  if ((mMode >= 2) && (last != 0)) {
    // 控制寄存器的最低位表示每个核心有自己的请求
    unsigned  requests = (registers.read (Control) & 1) != 0 ? domain.Cpus : 1;
    for (unsigned i = 0; i < requests; i++) { registers.write (Request + 4 * i, last); }
    mLast[&domain - mDomains] = last;
  }
  registers.release ();
}
// 在 bytes 大小的内存里按打乱的顺序逐个读取，每次的地址来自上一次读到的内容。返回平均每次多少皮秒
uint64_t Latency (size_t bytes)
{
  const uint32_t  lines = static_cast<uint32_t>(bytes / 64), step = 40503;  // 步长和行数互质，正好走遍每一行
  auto  *memory = static_cast<uint32_t *>(IOMallocAligned (bytes, 16384));
  if (memory == nullptr) { return 0; }
  for (uint32_t i = 0; i < lines; i++) { memory[i * 16] = static_cast<uint32_t>((static_cast<uint64_t>(i) + step) % lines) * 16; }
  uint32_t  at = 0;
  for (uint32_t i = 0; i < lines; i++) { at = memory[at]; }
  const uint32_t  reads = 100000;
  uint64_t  start = __builtin_arm_rsr64 ("CNTVCT_EL0");
  for (uint32_t i = 0; i < reads; i++) { at = memory[at]; }
  __asm__ volatile ("isb" : : "r" (at));
  uint64_t  ticks = __builtin_arm_rsr64 ("CNTVCT_EL0") - start;
  IOFreeAligned (memory, bytes);
  return ticks * 1000000000ull / (__builtin_arm_rsr64 ("CNTFRQ_EL0") / 1000) / reads;
}

void RaiseCache ()
{
  Registers  registers;
  if (!registers.adopt (mapPhysical (mCacheAddress, 0x1000, 0))) { IOLog ("Gts7lCpuFrequency: cannot map the cache clock\n"); return; }
  unsigned  last = 0;
  while ((last + 1 < Rows) && (Megahertz (registers.read (Table + 4 * (last + 1))) > Megahertz (registers.read (Table + 4 * last)))) { last++; }
  const uint32_t  enable = registers.read (0), before = registers.read (State), request = registers.read (Request);
  const uint64_t  cache = Latency (1 << 20), memory = Latency (32 << 20);
  if ((enable & 1) != 0 && last != 0) {
    registers.write (Request, last);
    mLast[cacheDomain] = last;
  }
  IODelay (500);
  const uint64_t  fastCache = Latency (1 << 20), fastMemory = Latency (32 << 20);
  IOLog ("Gts7lCpuFrequency: cache enable %x, state %x = %u MHz, request %u, %u rows %u to %u MHz\n", enable, before, (before & 0xff) * 192 / 10, request, last + 1,
         Megahertz (registers.read (Table)), Megahertz (registers.read (Table + 4 * last)));
  IOLog ("Gts7lCpuFrequency: cache now %u MHz; 1 MiB: %llu -> %llu ps per read, 32 MiB: %llu -> %llu ps\n", (registers.read (State) & 0xff) * 192 / 10, cache, fastCache,
         memory, fastMemory);
  registers.release ();
}

// SM-T870 的频率表，只在模拟时使用。三级缓存只知道行数和两端，中间的数值是推测的
constexpr uint16_t mSmall[] = { 300, 403, 518, 614, 691, 787, 883, 979, 1075, 1171, 1248, 1344, 1420, 1516, 1612, 1708, 1804 };
constexpr uint16_t mBig[] = { 710, 825, 940, 1056, 1171, 1286, 1382, 1478, 1574, 1670, 1766, 1862, 1958, 2054, 2150, 2246, 2342, 2419 };
constexpr uint16_t mPrime[] = { 844, 960, 1075, 1190, 1305, 1401, 1516, 1632, 1747, 1862, 1977, 2073, 2169, 2265, 2361, 2457, 2553, 2649, 2745, 2841, 3091 };
constexpr uint16_t mCache[] = { 300, 403, 518, 614, 710, 787, 844, 921, 1017, 1132, 1228, 1324, 1516, 1612 };
constexpr struct { const uint16_t *Table; unsigned Rows; } mTables[] = { { mSmall, 17 }, { mBig, 18 }, { mPrime, 21 }, { mCache, 14 } };

bool Adopt (unsigned domain)
{
  return (mRegisters[domain].base != nullptr) ||
         mRegisters[domain].adopt (mapPhysical (domain == cacheDomain ? mCacheAddress : mDomains[domain].Address, 0x1000, 0));
}

// 写入新档位到硬件报告变化之间的微秒数，最多等 5 毫秒
unsigned Settle (unsigned domain, unsigned row)
{
  const uint32_t  before = mRegisters[domain].read (State) & 0xff;
  const uint64_t  start = __builtin_arm_rsr64 ("CNTVCT_EL0"), rate = __builtin_arm_rsr64 ("CNTFRQ_EL0") / 1000;
  cpufreqRequest (domain, row);
  uint64_t  ticks = 0;
  while (((mRegisters[domain].read (State) & 0xff) == before) && (ticks < 5 * rate)) { ticks = __builtin_arm_rsr64 ("CNTVCT_EL0") - start; }
  return static_cast<unsigned>(ticks * 1000 / rate);
}
}  // namespace

unsigned cpufreqMode ()
{
  return mMode > 10 ? mMode - 10 : mMode;
}

bool cpufreqSimulated ()
{
  return mMode > 10;
}

unsigned cpufreqTable (unsigned domain, uint16_t *mhz)
{
  if (cpufreqSimulated ()) {
    memcpy (mhz, mTables[domain].Table, mTables[domain].Rows * sizeof (*mhz));
    return mTables[domain].Rows;
  }
  if ((mLast[domain] == 0) || !Adopt (domain)) { return 0; }
  for (unsigned i = 0; i <= mLast[domain]; i++) { mhz[i] = static_cast<uint16_t>(Megahertz (mRegisters[domain].read (Table + 4 * i))); }
  return mLast[domain] + 1;
}

void cpufreqRequest (unsigned domain, unsigned row)
{
  if (cpufreqSimulated ()) {
    mSimulated[domain] = row;
    return;
  }
  const Registers  &registers = mRegisters[domain];
  const unsigned   requests = (domain != cacheDomain) && ((registers.read (Control) & 1) != 0) ? mDomains[domain].Cpus : 1;
  for (unsigned i = 0; i < requests; i++) { registers.write (Request + 4 * i, row); }
}

unsigned cpufreqRunning (unsigned domain)
{
  if (cpufreqSimulated ()) { return mTables[domain].Table[mSimulated[domain]]; }
  return Adopt (domain) ? (mRegisters[domain].read (State) & 0xff) * 192 / 10 : 0;
}

// 先读大块，跟随负载时频率在这期间升上去
void cpufreqMemorySpeed (uint64_t *cache, uint64_t *memory)
{
  *memory = Latency (32 << 20);
  *cache  = Latency (1 << 20);
}

extern "C" void gts7l_cpufreq_log (void);

void cpufreqExamine ()
{
  if (cpufreqSimulated ()) { return; }
  static const char  *const names[] = { "cpu 0-3", "cpu 4-6", "cpu 7" };
  char      text[600];
  unsigned  down[3] = {}, up[3] = {};
  for (unsigned d = 0; d < 3; d++) {
    if ((mLast[d] == 0) || !Adopt (d)) { continue; }
    int  used = 0;
    for (unsigned i = 0; i <= mLast[d]; i++) {
      used += scnprintf (text + used, sizeof (text) - used, " %u:%u", Megahertz (mRegisters[d].read (Table + 4 * i)), mRegisters[d].read (Voltage + 4 * i) & 0xfff);
    }
    IOLog ("Gts7lCpuFrequency: %s MHz:mV%s\n", names[d], text);
    down[d] = Settle (d, 0);
  }
  // 最低档的实测值与表一致，说明计时器不受处理器频率影响
  IOSleep (2);
  IOLog ("Gts7lCpuFrequency: at the lowest rows\n");
  gts7l_cpufreq_log ();
  for (unsigned d = 0; d < 3; d++) {
    if ((mLast[d] != 0) && (mRegisters[d].base != nullptr)) { up[d] = Settle (d, mLast[d]); }
  }
  IOLog ("Gts7lCpuFrequency: a change shows after %u/%u, %u/%u, %u/%u us (down/up)\n", down[0], up[0], down[1], up[1], down[2], up[2]);
}

extern "C" void gts7l_cpufreq_start (void)
{
  if (!PE_parse_boot_argn ("gts7l-cpufreq", &mMode, sizeof (mMode)) || (mMode == 0)) { return; }
  if (cpufreqSimulated ()) {
    IOLog ("Gts7lCpuFrequency: simulated, level %u\n", cpufreqMode ());
    return;
  }
  Measure (nullptr);
  int  cpu = cpu_number ();
  IOLog ("Gts7lCpuFrequency: cpu %d runs at %u MHz\n", cpu, (cpu >= 0) && (cpu < 8) ? mMeasured[cpu] : 0);
  for (const Domain &domain : mDomains) { LogDomain (domain); }
  if (mMode >= 3) { RaiseCache (); }
}

bool performanceReduce (unsigned rows);  // Performance.cpp

// 每个域都比最高一档低 rows 档，不低于表里的第二行。返回最多能降几档
extern "C" int gts7l_cpufreq_reduce (int rows)
{
  unsigned    limit = 0;
  const bool  governed = performanceReduce (static_cast<unsigned>(rows));
  for (unsigned d = 0; d < 3; d++) {
    if ((mLast[d] == 0) || !Adopt (d)) { continue; }
    if (!governed) { cpufreqRequest (d, mLast[d] > (unsigned)rows + 1 ? mLast[d] - (unsigned)rows : 1); }
    limit = max (limit, mLast[d] - 1);
  }
  return static_cast<int> (limit);
}

// 所有核心都启动之后调用
extern "C" void gts7l_cpufreq_log (void)
{
  if ((mMode == 0) || cpufreqSimulated ()) { return; }
  cpu_broadcast_xcall_simple (TRUE, Measure, nullptr);
  IOLog ("Gts7lCpuFrequency: measured %u %u %u %u, %u %u %u, %u MHz\n", mMeasured[0], mMeasured[1], mMeasured[2], mMeasured[3],
         mMeasured[4], mMeasured[5], mMeasured[6], mMeasured[7]);
}
