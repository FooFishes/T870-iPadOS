// SPDX-License-Identifier: MIT
// SM-T870 的两颗协处理器：传感器处理器（SLPI）和音频处理器（ADSP）。
//
// 启动参数 gts7l-dsp，数字越大走得越远：
//   0 或没有   不接触硬件
//   1          只读公共内存、两颗处理器的状态和供电
//   2          另外请求供电，打开处理器之间的中断
//   3          另外装载固件，由安全世界核对签名并启动
//   4          另外等它报告“已经就绪”
//   5          另外连接 GLINK，列出它打开的通道。从这一级起 dsp_start 可用
//   6          另外连接消息网络，列出它的服务，询问它的进程的状态，回答 ADSP 的服务查询
//   7          另外连接传感器进程，提供配置文件（只有 SLPI）
//   8          另外查找传感器，请求数据，交给 Gts7lMotion（只有 SLPI）
//   9          同 8，每秒把读数写进日志，另外记录每个通道最初的消息和收发的数量
// 启动参数 gts7l-dsp-use：开机时启动哪一颗，1 是 SLPI（默认），2 是 ADSP，3 是两颗，0 是等别的驱动调用 dsp_start
//
// 每一步开始前先写一行日志。寄存器访问出错会使内核停止，最后一行日志就是停下的位置。
// 固件由 scripts/build-gts7l-dsp.py 从平板自己的分区备份里放进来，仓库里没有；缺少时在装载之前停下
#include <pexpert/pexpert.h>
#include "../Common/Registers.h"
#include "DspLink.h"
#include "DspSensors.h"

#define LOG(format, ...) IOLog("Gts7lDsp: " format "\n", ##__VA_ARGS__)

extern "C" const uint8_t gts7l_dsp_slpi_start[], gts7l_dsp_slpi_end[], gts7l_dsp_adsp_start[], gts7l_dsp_adsp_end[];

namespace {
// 设备树里保留内存的节点名和它的 reg 不一致，以 reg 为准。进程的名字和编号见 Linux 的 qcom_pd_mapper.c
const dsp::Facts facts[2] = {
  {"adsp", 1, 2, 3, 0x8a700000, 0x2c00000, 423, 606, 5, false, gts7l_dsp_adsp_start, gts7l_dsp_adsp_end,
   {{"msm/adsp/audio_pd", "avs/audio", 74}, {"msm/adsp/root_pd", nullptr, 74}}, true},
  {"slpi", 12, 3, 4, 0x89200000, 0x1500000, 424, 608, 9, true, gts7l_dsp_slpi_start, gts7l_dsp_slpi_end,
   {{"msm/slpi/sensor_pd", nullptr, 90}, {"msm/slpi/root_pd", nullptr, 90}}, false},
};
enum class Progress { none, busy, up, failed };
dsp::Link links[2];
Progress progress[2];
IOLock *startLock;                          // 保护 progress；同一时刻只启动一颗
unsigned level;

void arrived(unsigned client, unsigned signal) {
  for (dsp::Link &link : links) if (link.facts && link.facts->client == client) link.interrupted(signal);
}

// 传感器部分要等固件整理登记表，单独一个线程，不耽误等着 dsp_start 的驱动
void serveSensors(void *context, wait_result_t) {
  auto *link = static_cast<dsp::Link *>(context);
  if (!dsp::startFileServer(link)) LOG("sensors: no file service");
  else if (level >= 8) dsp::startSensors(link);
}

// 启动一颗处理器，走到 level 为止。返回它的 GLINK 是否可用
bool bringUp(Processor which) {
  const auto index = static_cast<unsigned>(which);
  dsp::Link &link = links[index];
  const dsp::Facts &f = facts[index];
  uint32_t state;
  link.facts = &f;
  link.verbose = level >= 9;
  if (!dsp::openShared()) return false;
  const bool already = link.running(&state);
  LOG("%s: state block %s, state %x, %zu bytes of firmware", f.name, link.stateIn ? "exists" : "is missing", state, static_cast<size_t>(f.firmwareEnd - f.firmware));
  dsp::logPower(f);
  if (level < 2) return false;
  if (!dsp::openInterrupts(arrived)) LOG("interrupts do not work, looking every 20 ms instead");
  if (already) LOG("%s: is already running, using it as it is", f.name);
  else {
    if (!dsp::requestPower(f)) return false;
    if (level < 3) return false;
    // 状态位要在启动之前准备好
    if (!link.openStates() || !dsp::startProcessor(f)) return false;
  }
  if (level < 4) return false;
  if (!link.openStates() || !link.waitReady(10000)) return false;
  if (level < 5 || !link.openGlink()) return false;
  if (level < 6) return true;
  if (!link.openNetwork()) LOG("%s: no message network", f.name);
  else if (which == Processor::sensors && level >= 7) dsp::startThread(serveSensors, &link);
  return true;
}

void begin(void *, wait_result_t) {
  uint32_t use = 1;
  if (!isThisChip()) { LOG("not an SM8250"); return; }
  PE_parse_boot_argn("gts7l-dsp-use", &use, sizeof use);
  LOG("level %u, processors %u", level, use);
  if (use & 1) LOG("slpi: %s", dsp_start(Processor::sensors) ? "is up" : "stopped here");
  if (use & 2) LOG("adsp: %s", dsp_start(Processor::audio) ? "is up" : "stopped here");
}
}  // namespace

bool dsp_start(Processor which) {
  const auto index = static_cast<unsigned>(which);
  if (index > 1 || !level || !startLock) return false;
  IOLockLock(startLock);
  while (progress[0] == Progress::busy || progress[1] == Progress::busy) IOLockSleep(startLock, progress, THREAD_UNINT);
  if (progress[index] == Progress::none) {
    progress[index] = Progress::busy;
    IOLockUnlock(startLock);
    const bool ok = isThisChip() && bringUp(which);
    IOLockLock(startLock);
    progress[index] = ok ? Progress::up : Progress::failed;
    IOLockWakeup(startLock, progress, false);
  }
  const bool up = progress[index] == Progress::up;
  IOLockUnlock(startLock);
  return up;
}
bool dsp_wait_process(Processor which, unsigned milliseconds) {
  const auto index = static_cast<unsigned>(which);
  if (index > 1 || !dsp_start(which)) return false;
  const unsigned waited = links[index].waitProcess(milliseconds);
  const bool up = __atomic_load_n(&links[index].processState, __ATOMIC_ACQUIRE) == PROCESS_UP;
  LOG("%s: %s is %s after %u ms", facts[index].name, facts[index].processes[0].name, process_state_name(links[index].processState), waited);
  return up;
}
DspChannel *dsp_open(Processor which, const char *name, DspReceive receive, void *context) {
  static const struct glink_need need[] = {{0x200, 0x14}, {0x1000, 2}};   // 前一组是设备树给音频通道的数量
  const auto index = static_cast<unsigned>(which);
  if (index > 1 || !receive || !dsp_start(which)) return nullptr;
  return links[index].open(name, need, 2, receive, context);
}

// 由 Gts7lPlatform 在 bsd_init 里调用
extern "C" void gts7l_dsp_start(void) {
  if (!PE_parse_boot_argn("gts7l-dsp", &level, sizeof level) || !level) return;
  startLock = IOLockAlloc();
  if (!startLock || !dsp::startThread(begin, nullptr)) LOG("cannot start");
}
