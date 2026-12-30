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
#include "../Common/Registers.h"
#include <pexpert/pexpert.h>

extern "C" unsigned int cpu_broadcast_xcall_simple (boolean_t self, void (*function)(void *), void *argument);
extern "C" int cpu_number (void);

namespace {
struct Domain { uint32_t Address, FirstCpu, Cpus; };
constexpr Domain  mDomains[] = { { 0x18591000, 0, 4 }, { 0x18592000, 4, 3 }, { 0x18593000, 7, 1 } };
constexpr uint32_t mCacheAddress = 0x18590000;  // 三级缓存，Linux 的 sm8250-epss-l3
enum : unsigned { State = 0x20, Control = 0xb0, Table = 0x100, Request = 0x320, Rows = 40 };

unsigned  mMode;
unsigned  mMeasured[8];  // MHz
unsigned  mLast[3];      // 各域的最高一档，0 表示没有接管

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
  if ((enable & 1) != 0 && last != 0) { registers.write (Request, last); }
  IODelay (500);
  const uint64_t  fastCache = Latency (1 << 20), fastMemory = Latency (32 << 20);
  IOLog ("Gts7lCpuFrequency: cache enable %x, state %x = %u MHz, request %u, %u rows %u to %u MHz\n", enable, before, (before & 0xff) * 192 / 10, request, last + 1,
         Megahertz (registers.read (Table)), Megahertz (registers.read (Table + 4 * last)));
  IOLog ("Gts7lCpuFrequency: cache now %u MHz; 1 MiB: %llu -> %llu ps per read, 32 MiB: %llu -> %llu ps\n", (registers.read (State) & 0xff) * 192 / 10, cache, fastCache,
         memory, fastMemory);
  registers.release ();
}
}  // namespace

extern "C" void gts7l_cpufreq_start (void)
{
  if (!PE_parse_boot_argn ("gts7l-cpufreq", &mMode, sizeof (mMode)) || (mMode == 0)) { return; }
  Measure (nullptr);
  int  cpu = cpu_number ();
  IOLog ("Gts7lCpuFrequency: cpu %d runs at %u MHz\n", cpu, (cpu >= 0) && (cpu < 8) ? mMeasured[cpu] : 0);
  for (const Domain &domain : mDomains) { LogDomain (domain); }
  if (mMode >= 3) { RaiseCache (); }
}

// 每个域都比最高一档低 rows 档，不低于表里的第二行。返回最多能降几档
extern "C" int gts7l_cpufreq_reduce (int rows)
{
  static Registers  registers[3];
  unsigned          limit = 0;
  for (unsigned d = 0; d < 3; d++) {
    if ((mLast[d] == 0) || ((registers[d].base == nullptr) && !registers[d].adopt (mapPhysical (mDomains[d].Address, 0x1000, 0)))) { continue; }
    unsigned  row = mLast[d] > (unsigned)rows + 1 ? mLast[d] - (unsigned)rows : 1;
    unsigned  requests = (registers[d].read (Control) & 1) != 0 ? mDomains[d].Cpus : 1;
    for (unsigned i = 0; i < requests; i++) { registers[d].write (Request + 4 * i, row); }
    limit = max (limit, mLast[d] - 1);
  }
  return static_cast<int> (limit);
}

// 所有核心都启动之后调用
extern "C" void gts7l_cpufreq_log (void)
{
  if (mMode == 0) { return; }
  cpu_broadcast_xcall_simple (TRUE, Measure, nullptr);
  IOLog ("Gts7lCpuFrequency: measured %u %u %u %u, %u %u %u, %u MHz\n", mMeasured[0], mMeasured[1], mMeasured[2], mMeasured[3],
         mMeasured[4], mMeasured[5], mMeasured[6], mMeasured[7]);
}
