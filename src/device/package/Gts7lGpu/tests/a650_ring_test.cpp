// 验证 A650Ring.cpp：用一个模拟的命令处理器逐条执行环里的命令，核对顺序、页表和完成编号。
// 编译：g++ -Itests/host -I. -I<UniXNU>/drivers/Adreno740 -I<UniXNU>/kits/AdrenoPM4 tests/a650_ring_test.cpp A650Ring.cpp <AdrenoPM4.c 编译出的目标文件>
#include "NativeAdrenoRing.h"
#include "GpuCore.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <vector>
#ifdef MESA_REGISTERS
static inline uint32_t fui(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
#define _mesa_float_to_half(f) ((uint16_t)(f))
#include "adreno_common.xml.h"
#include "a6xx_enums.xml.h"
#include "a7xx_enums.xml.h"
#include "adreno_pm4.xml.h"
#include "a6xx.xml.h"
#endif

static unsigned checks, failures;
static void check(bool ok, const char *what) { checks++; if (!ok && failures++ < 20) printf("失败：%s\n", what); }

constexpr uint64_t ringIova = 0x200000, pageIova = 0x300000;
constexpr uint32_t ringWords = 0x8000 / 4;
static uint32_t cpuRing[ringWords], ringMemory[ringWords], page[4096 / 4], registers[0x10000];
static uint64_t now, table;
static unsigned dropWrites, dropped, busy;
static bool silentBus;   // 总线不回应停止的请求

struct Buffer { uint64_t iova; uint32_t dwords; uint64_t table; uint32_t fence; bool fresh; };
static std::deque<Buffer> expected;   // 已经提交、应当按顺序执行的缓冲区
static bool invalidated, depth, color, startStamp;
static uint32_t lastFence, executed;

// 读到的命令头要通过独立实现的校验（每个字段连同校验位中 1 的个数为奇数）
static void step() {
  uint32_t reader = registers[GPU_CP_RB_RPTR], writer = registers[GPU_CP_RB_WPTR];
  if (reader == writer) return;
  auto word = [&](uint32_t i) { return ringMemory[(reader + i) % ringWords]; };
  uint32_t header = word(0), count = 0;
  if (header >> 28 == 7) {
    count = header & 0x3fff;
    uint32_t op = header >> 16 & 0x7f;
    check(__builtin_popcount(header & 0xbfff) % 2 == 1 && __builtin_popcount(header >> 16 & 0xff) % 2 == 1, "命令头校验");
    if (op == 0x53) { table = static_cast<uint64_t>(word(2)) << 32 | word(1); check(count == 4 && !word(3) && !word(4), "切换页表"); invalidated = false; }
    else if (op == 0x3e) {
      check(count == 3 && (word(1) & 0x3ffff) == 0x980 && (word(1) >> 18 & 0xfff) == 2 && word(1) >> 30 == 1, "记录时间");
      uint64_t at = static_cast<uint64_t>(word(3)) << 32 | word(2);
      check(at >= pageIova + 512 && at + 8 <= pageIova + 512 + 1024, "时间的位置");
      memcpy(&page[(at - pageIova) / 4], &now, 8);
      startStamp = true;
    } else if (op == 0x3f) {
      check(count == 3 && !expected.empty(), "多出来的缓冲区");
      if (!expected.empty()) {
        Buffer b = expected.front(); expected.pop_front();
        check((static_cast<uint64_t>(word(2)) << 32 | word(1)) == b.iova && word(3) == b.dwords, "缓冲区的地址和长度");
        check(table == b.table, "缓冲区执行时的页表");
        check(depth && color, "执行前没有让颜色和深度缓存失效");
        check(!b.fresh || invalidated, "换了程序却没有清空缓存");
        executed++;
      }
    } else if (op == 0x46) {
      uint32_t event = word(1) & 0xff;
      if (event == 0x18) depth = true; else if (event == 0x19) color = true; else if (event == 0x31) invalidated = true;
      else if (event == 4) {
        check(count == 4 && word(1) >> 31, "完成事件要带中断");
        check((static_cast<uint64_t>(word(3)) << 32 | word(2)) == pageIova + 4, "完成编号的位置");
        check(word(4) > lastFence && registers[0x885] == word(4), "完成编号要递增，并先写到暂存寄存器");
        lastFence = word(4);
        // 第 30 位（TIMESTAMP）置 1 时，硬件写的是按 8 字节对齐的 64 位时间戳，而不是命令里的编号
        if (word(1) >> 30 & 1) memcpy(&page[0], &now, 8); else page[1] = lastFence;
        depth = color = false;
      } else check(false, "没有预料到的事件");
    } else check(op == GPU_OP_NOP, "没有预料到的命令");
  } else if (header >> 28 == 4) {
    count = header & 0x7f;
    check(__builtin_popcount(header & 0xff) % 2 == 1 && __builtin_popcount(header >> 8 & 0xfffff) % 2 == 1, "寄存器命令头校验");
    for (uint32_t i = 0; i < count; i++) registers[(header >> 8 & 0x3ffff) + i] = word(1 + i);
  } else check(false, "不认识的命令头");
  registers[GPU_CP_RB_RPTR] = (reader + 1 + count) % ringWords;
}
static void run() { while (registers[GPU_CP_RB_RPTR] != registers[GPU_CP_RB_WPTR] && failures < 20) step(); }

void IODelay(unsigned us) { now += us; if (busy) busy--; registers[GPU_RBBM_STATUS] = busy ? 0x800001 : 1; }
static int writeRegister(void *, uint32_t reg, uint32_t value) {
  if (reg == GPU_CP_RB_WPTR && dropWrites) { dropWrites--; dropped = 1; return 0; }
  registers[reg] = value;
  if (reg == GPU_RBBM_GBIF_HALT || reg == GPU_GBIF_HALT) registers[reg + 1] = silentBus ? 0 : value;
  return 0;
}
static int readRegister(void *, uint32_t reg, uint32_t *value) { *value = registers[reg]; return 0; }
static int nothing(void *) { return 0; }
// 环有两份：CPU 写的一份，写回以后处理器才看得到的一份
static int publish(void *, const volatile uint32_t *from, size_t bytes) {
  size_t first = from - cpuRing;
  if (from < cpuRing || first >= ringWords) return 0;
  check(first + bytes / 4 <= ringWords, "写回的范围");
  for (size_t i = 0; i < bytes / 4; i++) ringMemory[first + i] = cpuRing[first + i];
  return 0;
}
static int acquire(void *, volatile uint32_t *, size_t) { return 0; }
static int fenceStatus(void *, int clear, uint32_t *status) { if (clear) dropped = 0; *status = dropped; return 0; }
static uint64_t clockNow(void *) { return now += 3; }
static int clockIdle(void *) { step(); return 0; }

static uint32_t submit(NativeAdrenoRing &ring, uint64_t tableNow, uint32_t context, unsigned buffers, uint32_t number, IOReturn *status) {
  static uint64_t lastTable; static uint32_t lastContext;
  std::vector<uint32_t> words;
  std::vector<Buffer> list;
  ring.useContext(context);
  if (tableNow) ring.useTable(tableNow);
  for (unsigned i = 0; i < buffers; i++) {
    uint64_t iova = 0x100000000ull + (static_cast<uint64_t>(rand()) << 6);
    uint32_t dwords = rand() % 100000 + 1;
    words.insert(words.end(), {0x70bf8003u, static_cast<uint32_t>(iova), static_cast<uint32_t>(iova >> 32), dwords});
    list.push_back({iova, dwords, tableNow, 0, tableNow != lastTable || context != lastContext});
  }
  uint32_t fence = 0;
  *status = number ? ring.submitFramed(words.data(), words.size(), number, &fence) : ring.submitFramed(words.data(), words.size(), &fence);
  if (!*status) { expected.insert(expected.end(), list.begin(), list.end()); lastTable = tableNow; lastContext = context; }
  else check(!fence, "失败时编号应为 0");
  return fence;
}

int main() {
#ifdef MESA_REGISTERS
  check(PC_CCU_INVALIDATE_DEPTH == 0x18 && PC_CCU_INVALIDATE_COLOR == 0x19 && CACHE_INVALIDATE == 0x31 && CACHE_FLUSH_TS == 4, "事件编号");
  check(CP_REG_TO_MEM == 0x3e && CP_SMMU_TABLE_UPDATE == 0x53 && CP_INDIRECT_BUFFER == 0x3f, "操作码");
  check(REG_A6XX_CP_SCRATCH(2) == 0x885 && REG_A6XX_CP_IB2_BASE == GPU_CP_IB1_BASE + 3 && REG_A6XX_CP_IB2_REM_SIZE == GPU_CP_IB1_BASE + 5, "寄存器");
  check(REG_A6XX_CP_ROQ_AVAIL_IB1 == 0x949 && REG_A6XX_CP_ROQ_AVAIL_IB2 == 0x94a && REG_A6XX_GBIF_HALT_ACK == GPU_GBIF_HALT + 1 &&
        REG_A6XX_RBBM_GBIF_HALT_ACK == GPU_RBBM_GBIF_HALT + 1, "寄存器 2");
#endif
  NativeAdrenoRingIo io{};
  io.write32 = writeRegister; io.read32 = readRegister; io.barrier = nothing; io.fence_status = fenceStatus;
  NativeAdrenoRingCache cache{nullptr, publish, acquire};
  NativeAdrenoRingClock clock{nullptr, clockNow, clockIdle}, impatient{nullptr, clockNow, nullptr};
  NativeAdrenoRing ring;
  registers[GPU_RBBM_STATUS] = 1;
  check(ring.attach(&io, &cache, cpuRing, 5000, ringIova, page, sizeof page, pageIova) == kIOReturnBadArgument, "长度不是 2 的幂");
  check(ring.attach(&io, &cache, cpuRing, sizeof ringMemory, ringIova + 4096, page, sizeof page, pageIova) == kIOReturnBadArgument, "没有对齐");
  check(!ring.attach(&io, &cache, cpuRing, sizeof ringMemory, ringIova, page, sizeof page, pageIova), "连接");
  check(registers[GPU_CP_RB_CNTL] == 0x0800020c && registers[GPU_CP_RB_BASE] == ringIova, "环的寄存器");
  check(ring.attach(&io, &cache, cpuRing, sizeof ringMemory, ringIova, page, sizeof page, pageIova) == kIOReturnBusy, "重复连接");

  uint32_t fence = 0, observed = 0;
  const uint32_t nop = 0x70108000;
  check(!ring.submit(&nop, 1, &fence) && fence == 1 && ring.outstanding() == 1, "第一次提交");
  check(ring.wait(1, &impatient, 100, &observed) == NativeAdrenoRingFenceTimeout && observed == 0, "没有执行时应当超时");
  check(ring.wait(1, &clock, 100000, &observed) == NativeAdrenoRingFenceComplete && observed == 1 && !ring.outstanding(), "等到完成");
  check(ring.wait(2, &clock, 100, &observed) == NativeAdrenoRingFenceArgument, "还没有发出的编号");

  // 随机提交：不同的程序、缓冲区个数、时间记录、被丢弃的写指针；CP 落后时要拒绝而不是覆盖
  srand(6502);
  ring.tableInstalled(0);
  unsigned accepted = 0, refused = 0, switches = 0;
  uint64_t tables[4] = {0x10001171f0000ull, 0x20001172a0000ull, 0x30001173b0000ull, 0x40001174c0000ull}, current = 0;
  uint32_t context = 0, newest = 1;
  for (int i = 0; i < 15000 && failures < 20; i++) {
    if (rand() % 3 == 0) { unsigned n = rand() % 4; if (tables[n] != current) switches++; current = tables[n]; context = n + 1; }
    else if (!current) { current = tables[0]; context = 1; switches++; }
    ring.setTimeline(rand() % 2);
    if (rand() % 50 == 0) dropWrites = rand() % 5 + 1;
    IOReturn status;
    uint32_t number = rand() % 4 ? 0 : newest + 1 + rand() % 3, before = ring.writePointer();
    fence = submit(ring, current, context, rand() % 160 + 1, number, &status);
    if (!status) { check(fence == (number ? number : newest + 1), "编号"); newest = fence; accepted++; }
    else { refused++; check(status == kIOReturnNoResources && ring.writePointer() == before, "拒绝时不能移动"); run(); }
    for (int k = rand() % 60; k--;) step();  // 比提交慢，环会逐渐填满
    if (rand() % 20 == 0) {
      check(ring.wait(newest, &clock, 10000000, &observed) == NativeAdrenoRingFenceComplete && observed == newest && expected.empty(), "全部完成");
      uint32_t rows = 0; uint64_t base; uint32_t size;
      for (uint32_t at = 0; at < 64; at++) if (!ring.ibBefore((ring.writePointer() - at) % ringWords, &base, &size)) rows++;
      check(rows >= 1, "找到最后一个缓冲区");
    }
  }
  run();
  check(expected.empty() && accepted > 5000 && refused > 100 && switches > 1000 && executed > 100000, "随机测试的覆盖");
  check(ring.submitFramed(&nop, 1, newest, &fence) == kIOReturnBadArgument, "编号不能倒退");

  uint64_t begin, end;
  ring.setTimeline(true);
  IOReturn status;
  fence = submit(ring, current, context, 1, 0, &status);
  run();
  check(ring.timeline(fence, &begin, &end) == 31 && begin && end >= begin && startStamp, "时间记录");

  // 空闲判断、停总线、重新开始、挂起时的记录
  busy = 5;
  registers[GPU_RBBM_STATUS] = 0x800001;
  check(!ring.idle(&clock, 100000) && !busy, "等到空闲");
  busy = 100000; registers[GPU_RBBM_STATUS] = 0x800001;
  check(ring.idle(&clock, 200) == kIOReturnTimeout, "一直忙时超时");
  busy = 0;
  uint32_t state[NativeAdrenoRingStallWords], ack[2];
  check(!ring.stallState(state) && state[9] == ring.writePointer() && !state[21], "挂起记录");
  check(!ring.busHalt(true, 100) && !ring.drainBus(ack) && ack[0] && ack[1] && !registers[GPU_GBIF_HALT], "停总线");
  // 没有回应时不能说成功，但要放开总线，环也还能用
  silentBus = true;
  check(ring.drainBus(ack) == kIOReturnTimeout && !ack[0] && !ack[1] && !registers[GPU_GBIF_HALT] && !ring.poisoned(), "总线没有回应");
  check(ring.busHalt(true, 100) == kIOReturnTimeout, "停总线超时");
  silentBus = false;
  registers[GPU_CP_RB_RPTR] = 0; lastFence = 0;
  check(!ring.restart(777) && !ring.outstanding() && !ring.fenceValue(&observed) && observed == 777, "重新开始");
  expected.clear();
  table = 0;
  fence = submit(ring, tables[2], 9, 3, 0, &status);
  run();
  check(!status && fence == 778 && page[1] == 778 && expected.empty() && table == tables[2], "重新开始后的提交要重新切换页表");
  registers[GPU_CP_RB_RPTR] = ringWords;
  check(ring.submit(&nop, 1, &fence) == kIOReturnIOError && ring.poisoned() && ring.submit(&nop, 1, &fence) == kIOReturnNotReady, "读指针无效时停用");
  printf("%s：%u 项检查，%u 项失败（接受 %u 次，拒绝 %u 次，执行 %u 个缓冲区）\n", failures ? "FAIL" : "PASS", checks, failures, accepted, refused, executed);
  return failures != 0;
}
