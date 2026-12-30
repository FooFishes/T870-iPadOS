// 用模拟的显示控制器、SMMU、显示组件和插件运行真正的 Scanout.cpp 和 DisplayMemory.cpp。屏幕正在读的内存不能让 GPU 写，
// 也不能还给系统；组件没有收下的画面不能显示。
// 时间只在驱动等待和测试推进时前进。编译方法见 run.sh
#include <cstdlib>
#include <initializer_list>
#include <map>
#include <vector>
#include "KernelFake.h"
// 电脑上没有这条屏障指令，去掉
#define __asm__ if (0) asm
#include "../Scanout.cpp"
#undef __asm__

extern "C" uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count, IOMemoryDescriptor *memory);
extern "C" void native_dpu_set_scanout_slot(unsigned slot, uint64_t physical) __attribute__((weak));

namespace {
unsigned checks, failures;
void check(bool ok, const char *what) { checks++; if (!ok && failures++ < 20) printf("失败：%s\n", what); }

constexpr uint64_t us = 1000, ms = 1000000, period = 8333333, base = 0x9c000000, frameLength = 6400 * 2560, block[2] = {base, base + frameLength};
constexpr uint64_t window[4] = {0x40000000, 0x42000000, 0x44000000, 0x46000000};
constexpr uint32_t panelLines = 2594;
uint32_t registers[controllerBytes / 4], bootMode;
uint32_t &reg(uint32_t offset) { return registers[offset / 4]; }

// 模拟的 SMMU：按最近一次同步成功时的映射表取数
constexpr uint64_t pool = 0xd0000000, tableWords = 0x80000 / 8;
uint64_t tables[tableWords];
struct Smmu {
  std::vector<uint64_t> used;
  bool broken, damage;                           // 同步失败；失败的同时映射表里坏了一项
  uint64_t *leaf(uint64_t *from, uint64_t at) {
    uint64_t table = 0;
    for (const unsigned shift : {30u, 21u}) table = ((from[table * 512 + (at >> shift & 511)] & 0xfffffffff000) - pool) / 4096;
    return from + table * 512 + (at >> 12 & 511);
  }
  uint64_t translate(uint64_t at) { return used.empty() ? at : (*leaf(used.data(), at) & 0xfffffffff000) + (at & 4095); }
} smmu;

// 系统的画面，每块固定在自己的位置。没有人固定住时就算还给了系统
constexpr uint64_t surfaceBase = 0x880000000, surfaceStep = 0x2000000;
IOMemoryDescriptor surfaces[64];
uint64_t place(const IOMemoryDescriptor *s) { return surfaceBase + static_cast<uint64_t>(s - surfaces) * surfaceStep; }
bool released(uint64_t page) { return page >= surfaceBase && !surfaces[(page - surfaceBase) / surfaceStep].wired; }

// 模拟的面板和控制器：每次刷新时，如果提交过，就换到寄存器里的地址
struct Panel {
  uint64_t now, spun, scanning, writing, refreshes, overwritten, dangling;
  std::map<uint64_t, uint64_t> content;          // 每块内存里是第几帧
  uint64_t onScreen;                             // 屏幕上是第几帧
  uint32_t changes;                              // 换过几次画面
  uint64_t changedAt, gap;                       // 最近一次换画面是第几次刷新，和前一次隔了几次
  bool frozen;

  void place() {
    if (frozen) return;
    reg(panel + kPanelFrames) = static_cast<uint32_t>(now / period);
    reg(panel + kPanelLines) = static_cast<uint32_t>(now % period * panelLines / period);
  }
  void refresh() {
    refreshes++;
    if (frozen || !(reg(path + kPathFlush) & flushBits)) return;
    reg(path + kPathFlush) = 0;
    scanning = reg(pipes[0].base + kPipeAddress);
    onScreen = content[scanning];
    changes++;
    gap = now / period - changedAt;
    changedAt = now / period;
  }
  void look() { overwritten += writing && writing == scanning; dangling += released(smmu.translate(scanning)); }
  void advance(uint64_t ns) {
    for (const uint64_t end = now + ns; now < end;) {
      const uint64_t next = (now / period + 1) * period;
      look();
      now = next < end ? next : end;
      if (now == next) refresh();
      look();
    }
    place();
  }
} lcd;

// 模拟的显示组件，只留下它交接画面的规则：每次交付序号加一；序号对不上时拒收；收下以后通知结果
struct Component {
  uint64_t sequence;
  bool offered, refuse;
  unsigned completed, failed;
} component;
int display;
const NativeDpuBackendOps *ops;
uint64_t newest;                                 // 最近画好的一帧
IOMemoryDescriptor *surface[4];                  // 每个窗口里的画面
unsigned nextSurface;

// 组件把另一块画面放进这个窗口：先放开原来的，再映射新的。返回窗口能不能用
void letGo(unsigned slot) {
  if (!surface[slot]) return;
  surface[slot]->complete();
  surface[slot]->release();
  surface[slot] = nullptr;
}
bool replace(unsigned slot) {
  if (surface[slot]) {
    if (native_dpu_set_scanout_slot) native_dpu_set_scanout_slot(slot, 0);
    letGo(slot);
    lcd.look();
  }
  while (surfaces[nextSurface % 64].wired) nextSurface++;
  IOMemoryDescriptor *to = surfaces + nextSurface++ % 64;
  uint64_t pages[4000];
  for (unsigned i = 0; i < 4000; i++) pages[i] = place(to) + i * 4096;
  to->prepare();
  to->retain();
  surface[slot] = to;
  if (native_ufs_dpu_map(slot, pages, 4000, to) == window[slot]) return true;
  letGo(slot);
  return false;
}
// 屏幕是不是在读，或者随时会读这一帧
bool inUse(uint64_t at) { return screen.used(at, frameLength); }
// 有人看了一眼上一次切换生效没有
void glance() { IOLockLock(lock); settle(); IOLockUnlock(lock); }

void boot(uint32_t mode) {
  lcd = {};
  component = {};
  memset(registers, 0, sizeof registers);
  active = direct = wanted = urgent = false;
  screen = {};
  turn = {};
  rhythm = {};
  flushBits = 0;
  memset(addresses, 0, sizeof addresses);
  flips = waits = waitTicks = longestWait = stuck = outdated = 0;
  ops = nullptr;
  newest = 0;
  reg(pipes[0].base + kPipeSize) = 1600 | 2560 << 16;
  reg(pipes[0].base + kPipeAddress) = base;
  reg(pathBase) = 1;
  reg(panel) = 1;
  reg(panel + kPanelLine) = 1000 << 16;
  reg(panel + kPanelFrame) = 1000 * panelLines;
  lcd.scanning = base;
  bootMode = mode;
  smmu = {};
  for (unsigned i = 0; i < 4; i++) letGo(i);
  windows = {};
  gts7l_scanout_start(base, 6400, 2560);
  check(active && (mode < 3 || (direct && ops)), "启动");
  for (unsigned i = 0; i < 4 && mode == 3; i++) check(replace(i), "映射窗口");
}

// 组件交出一帧，由插件复制。返回组件有没有收到结果
bool copyFrame(uint64_t number, uint64_t copyNs, bool ok = true) {
  component.sequence++;
  component.offered = true;
  const NGPWait wait = {16};
  NGPSwap swap = {};
  if (native_gop_handoff_call(NGP_METHOD_WAIT_SWAP, nullptr, &wait, sizeof wait, &swap, sizeof swap)) return false;
  const uint64_t to = block[swap.sequence & 1];
  lcd.writing = to;
  lcd.advance(copyNs);
  lcd.writing = 0;
  if (ok) lcd.content[to] = number;
  const NGPComplete done = {swap.sequence, ok ? 0u : 0xe00002bcu, 0};
  const IOReturn status = native_gop_handoff_call(NGP_METHOD_COMPLETE_SWAP, nullptr, &done, sizeof done, nullptr, 0);
  if (ok && !status) newest = number;
  return !status;
}
// CPU 画在第一块，画完换过去
void drawFrame(uint64_t number) {
  lcd.content[block[0]] = newest = number;
  if (lcd.scanning == block[0]) lcd.onScreen = number;
  gts7l_scanout_show_first();
}
void present(uint64_t at, uint32_t row = 6400) {
  native_dpu::LayerDesc layer = {};
  layer.active = true;
  layer.format = native_dpu::kFmtBgra8;
  layer.stride = row;
  layer.iova = static_cast<uint32_t>(at);
  check(ops->present(nullptr, &layer, 1, false, nullptr), "不能让组件自己写寄存器");
}
bool latched() { uint64_t hint = 0; return ops->pollLatched(nullptr, &hint); }
// 等到所有提交都生效。组件每 0.5 毫秒看一次
unsigned settleAll() {
  unsigned polls = 0;
  for (; !latched() && polls < 200; polls++) lcd.advance(500 * us);
  return polls;
}

// 稳定的 120 帧，插件每帧复制 3 毫秒
void steady() {
  boot(2);
  constexpr unsigned frames = 2000;
  const uint64_t before = lcd.refreshes;
  for (unsigned i = 1; i <= frames; i++) check(copyFrame(i, 3 * ms), "每帧都交到插件手里");
  const uint64_t used = lcd.refreshes - before;
  lcd.advance(2 * period);
  check(!lcd.overwritten && lcd.onScreen == frames, "不写屏幕上的那块，最后一帧显示出来");
  const double waited = waits ? static_cast<double>(waitTicks) / waits / us : 0, spun = static_cast<double>(lcd.spun) / frames / us;
  printf("120 帧复制：%u 帧用了 %llu 次刷新，每帧等待 %.0f 微秒，其中空转 %.0f 微秒\n", frames, static_cast<unsigned long long>(used), waited, spun);
  check(used <= frames + 2, "每次刷新都有新的一帧");
  check(spun < 1, "等待时不空转");
}

// 复核里的情况：第 1 帧失败，CPU 画在第一块，序号 2 又让插件写第一块。从直接显示换回复制时也一样
void parity() {
  for (unsigned skipped = 0; skipped < 4; skipped++) {
    boot(2);
    component.sequence = skipped;
    check(copyFrame(1, 3 * ms, false), "第 1 帧交到插件手里");
    drawFrame(1);
    lcd.advance(2 * period);
    check(copyFrame(2, 3 * ms) && !lcd.overwritten, "失败以后不写屏幕上的那块");
    lcd.advance(2 * period);
    check(lcd.onScreen == 2, "失败以后的一帧显示出来");
    boot(3);
    component.sequence = skipped;
    lcd.content[window[0]] = 5;
    present(window[0]);
    check(settleAll() < 20 && lcd.onScreen == 5, "直接显示");
    present(base);
    if (skipped & 2) settleAll();
    check(copyFrame(6, 3 * ms) && !lcd.overwritten, "从直接显示换回来时不写屏幕上的那块");
    settleAll();
    check(lcd.onScreen == 6, "换回来以后显示新画面");
  }
}

// 复核里的情况：组件拒收完成通知
void refusals() {
  boot(2);
  for (unsigned i = 1; i <= 3; i++) copyFrame(i, 3 * ms);
  lcd.advance(2 * period);
  const uint32_t before = lcd.changes;
  component.refuse = true;
  check(!copyFrame(4, 3 * ms), "组件拒收");
  component.refuse = false;
  lcd.advance(3 * period);
  check(lcd.changes == before && lcd.onScreen == 3, "组件没有收下的画面不显示");
  check(copyFrame(5, 3 * ms), "之后照常");
  lcd.advance(2 * period);
  check(lcd.onScreen == 5 && !lcd.overwritten, "之后照常显示");
}

// 复核里的情况：连续换几次，前面的都还没有生效
void replaced() {
  boot(3);
  for (unsigned i = 0; i < 4; i++) lcd.content[window[i]] = 10 + i;
  present(window[0]);
  settleAll();
  lcd.advance(ms);
  for (unsigned i = 1; i < 4; i++) present(window[i]);
  check(inUse(window[0]), "屏幕还在读原来的画面");
  check(inUse(window[1]), "第一次提交随时可能生效，不能忘记");
  check(inUse(window[3]), "最新的画面在等着显示");
  check(!latched(), "没有显示出来之前不能说已经生效");
  settleAll();
  check(lcd.onScreen == 13 && inUse(window[3]), "最后显示最新的画面");
  check(!inUse(window[0]) && !inUse(window[1]) && !inUse(window[2]), "旧的画面都不再使用");
}

// 面板停住：不能把屏幕上的内存交给插件；继续以后恢复正常
void frozen() {
  boot(2);
  for (unsigned i = 1; i <= 4; i++) copyFrame(i, 3 * ms);
  lcd.frozen = true;
  const uint64_t began = lcd.now;
  check(!copyFrame(5, 3 * ms) && component.failed == 1 && !component.offered, "一直没有生效时交还组件");
  check(lcd.now - began < 70 * ms && stuck == 1, "等待有上限");
  drawFrame(5);
  lcd.frozen = false;
  for (unsigned i = 0; i < 4; i++) { lcd.advance(period); glance(); }
  check(lcd.onScreen == 5, "继续以后显示最新的画面");
  for (unsigned i = 6; i <= 9; i++) check(copyFrame(i, 3 * ms), "继续以后照常");
  lcd.advance(2 * period);
  check(lcd.onScreen == 9 && !lcd.overwritten, "继续以后照常显示");
}

// 复核里的情况：不是每次刷新都有人看。记下的间隔必须和屏幕上真正的间隔一样，说不清时不能算成“每次刷新一帧”
void statistics() {
  boot(3);
  srand(3);
  unsigned counted = 0;
  for (unsigned i = 0; i < 3000; i++) {
    uint32_t before[6];
    memcpy(before, rhythm.gaps, sizeof before);
    present(window[i & 1]);
    if (rand() % 3) settleAll(); else { lcd.advance(rand() % 5 * period + ms); settleAll(); }
    unsigned bucket = 6;
    for (unsigned b = 0; b < 6; b++) if (rhythm.gaps[b] != before[b]) bucket = b;
    if (bucket < 6) counted++;
    if (bucket < 4) check(lcd.gap == bucket + 1, "记下的间隔就是屏幕上的间隔");
    if (bucket == 4) check(lcd.gap > 4 && lcd.gap <= 12, "记下的间隔就是屏幕上的间隔");
    lcd.advance(rand() % 3 * period + rand() % 8 * ms);
  }
  check(counted > 1000, "大部分帧都量得到");
}

uint64_t target(unsigned slot) { return smmu.translate(window[slot]); }

// 复核里的情况：刚回到引导程序的画面，切换还没有生效，组件就释放原来窗口里的画面，放进新的
void vacating() {
  for (unsigned early = 0; early < 9; early++) {
    boot(3);
    lcd.content[window[0]] = 5;
    present(window[0]);
    settleAll();
    lcd.advance(early * ms);
    present(base);
    check(replace(0) && !lcd.dangling, "屏幕离开以后才释放画面");
    check(lcd.onScreen != 5, "已经换到引导程序的画面");
    lcd.content[window[0]] = 6;
    present(window[0]);
    settleAll();
    check(lcd.onScreen == 6 && !lcd.dangling, "窗口照常使用");
    // 组件释放还在显示的画面：没有别的切换在等，要自己换走
    replace(0);
    check(!lcd.dangling, "正在显示的画面也等屏幕离开才释放");
  }
  // 面板停住，等不到屏幕离开：窗口改为指向一直有效的内存，屏幕不会读到还给系统的
  boot(3);
  present(window[1]);
  settleAll();
  lcd.frozen = true;
  present(base);
  const uint64_t began = lcd.now;
  check(!replace(1) && target(1) == base, "停住的窗口指向引导程序的画面");
  check(lcd.now - began < 130 * ms, "等待有上限");
  lcd.advance(100 * ms);
  check(!lcd.dangling, "面板停住时也不读还给系统的内存");
}

// 复核里的情况：映射改好了，同步没有成功
void unsynced() {
  for (const bool damaged : {false, true}) {
    boot(3);
    lcd.content[base] = 1;
    lcd.content[window[2]] = 9;
    smmu.broken = true;
    smmu.damage = damaged;
    check(!replace(2), "没有同步成功的窗口不能用");
    if (!damaged) check((*smmu.leaf(tables, window[2]) & 0xfffffffff000) == base, "指回引导程序的画面");
    present(window[2]);
    lcd.advance(2 * period);
    check(lcd.onScreen == 1 && !lcd.dangling, "没有同步成功的窗口不会显示");
    smmu.broken = smmu.damage = false;
    check(!replace(3), "隔一段时间再试");
    lcd.advance(1100 * ms);
    // 映射表坏了一项，指不回去：同步能成功也不能再用，因为那个窗口还指着还给系统的内存
    check(replace(3) == !damaged, "先指回去，再恢复");
    if (!damaged) { check(replace(2), "恢复以后照常使用"); continue; }
    *smmu.leaf(tables, window[2] + 4096 * 100) = (base + 4096 * 100) | 3;
    lcd.advance(1100 * ms);
    check(replace(2) && replace(3), "修好以后恢复");
  }
}

// 复核里的情况：面板停住，同步也失败。硬件还会读旧画面，而组件照样释放。驱动自己留着引用，确认以后才放开
void cornered() {
  for (unsigned slot = 0; slot < 4; slot++)
    for (const bool panelFirst : {false, true}) {
      boot(3);
      lcd.content[window[slot]] = 5;
      present(window[slot]);
      settleAll();
      lcd.frozen = smmu.broken = true;
      present(base);
      IOMemoryDescriptor *const old = surface[slot];
      const unsigned other = (slot + 1) % 4;
      const uint64_t began = lcd.now;
      check(!replace(slot) && lcd.now - began < 130 * ms, "等待有上限");
      check(old->wired == 1 && old->held == 1, "组件释放以后，驱动还留着旧画面");
      for (unsigned i = 0; i < 5; i++) { lcd.advance(1100 * ms); check(!replace(other), "确认之前不再直接显示"); }
      check(!lcd.dangling && old->wired == 1, "确认之前一直留着");
      if (panelFirst) { lcd.frozen = false; lcd.advance(2 * period); check(!replace(slot), "同步没有恢复时仍然不能用"); }
      else { smmu.broken = false; lcd.advance(1100 * ms); check(replace(other), "同步恢复以后，别的窗口可以用"); }
      check(!old->wired && !old->held, "屏幕离开或者同步成功以后放开");
      lcd.frozen = smmu.broken = false;
      lcd.advance(1100 * ms);
      check(replace(slot), "都恢复以后照常使用");
      lcd.content[window[slot]] = 6;
      present(window[slot]);
      settleAll();
      check(lcd.onScreen == 6 && !lcd.dangling, "都恢复以后照常显示");
    }
  // 平时不多留：换过很多次以后，只有四个窗口里的画面还固定着，组件和驱动各一次
  boot(3);
  for (unsigned i = 0; i < 200; i++) check(replace(i % 4), "换画面");
  int wired = 0;
  for (const IOMemoryDescriptor &s : surfaces) wired += s.wired;
  check(wired == 8, "引用不会越积越多");
}

// 复核里的情况：显示窗口里靠后的地址；同一个窗口连续申请两次。组件现在不会这样做
void overlaps() {
  boot(3);
  for (unsigned slot = 0; slot < 4; slot++) {
    present(window[slot] + 4096);
    settleAll();
    check(screen.newest().at == base, "窗口里正好映射了一帧，靠后的地址会读到上一帧的映射");
    check(gts7l_scanout_claim(slot), "没有显示就可以申请");
    gts7l_scanout_finish(slot, 32u << 20);
    present(window[slot] + 4096);
    settleAll();
    check(screen.newest().at == window[slot] + 4096 && !gts7l_scanout_claim(slot), "只要有一部分在屏幕上，窗口就在用");
    present(base);
    settleAll();
    check(gts7l_scanout_claim(slot) && !gts7l_scanout_claim(slot), "正在改的窗口不能再申请");
    present(window[slot]);
    settleAll();
    check(screen.newest().at == base, "正在改的窗口不显示");
    // 只映射了 3999 页，一帧要 4000 页：最后一页还是上一帧的
    gts7l_scanout_finish(slot, 3999 * 4096);
    present(window[slot]);
    settleAll();
    check(screen.newest().at == base, "没有映射完整的画面不显示");
    check(gts7l_scanout_claim(slot), "改完以后又可以申请");
    gts7l_scanout_finish(slot, 32u << 20);
  }
  present(window[1] + (20u << 20));
  settleAll();
  check(screen.newest().at == base, "不显示跨过两个窗口的画面");
}

// 随机混合：复制成功、失败、被拒收，CPU 画，直接显示
void mixed() {
  boot(3);
  srand(7);
  bool boots = true;                               // 组件现在用引导程序的内存
  uint64_t presented = 0;
  for (uint64_t number = 1; number <= 6000; number++) {
    const int what = rand() % 16;
    if (what < 3) {
      const unsigned slot = rand() % 4;
      const uint64_t at = window[slot];
      if (!boots) settleAll();                     // 直接显示时，组件等上一帧生效才交下一帧，而且不动正在显示的窗口
      if (!boots && at == presented) continue;
      check(replace(slot), "空闲的窗口可以换画面");
      lcd.content[at] = newest = number;
      presented = at;
      present(at);
      boots = false;
    } else {
      if (!boots) { drawFrame(newest); boots = true; }
      if (what < 5) drawFrame(number);
      else if (what == 5) copyFrame(number, 3 * ms, false);
      else if (what == 6) { component.refuse = true; copyFrame(number, 3 * ms); component.refuse = false; }
      else copyFrame(number, (1 + rand() % 12) * ms);
    }
    lcd.advance(rand() % 9000 * us);
    if (rand() % 8) continue;
    check(settleAll() < 60, "提交总会生效");
    check(lcd.onScreen == newest, "停下来以后屏幕上是最新的一帧");
  }
  check(!lcd.overwritten, "混合使用时也不写屏幕正在读的那块");
  check(!lcd.dangling, "混合使用时也不读还给系统的内存");
}
}  // namespace

// ---- 内核 ----
uint64_t IOMemoryMap::getVirtualAddress() { return reinterpret_cast<uint64_t>(registers); }
IODeviceMemory *IODeviceMemory::withRange(uint64_t, uint64_t) { static IODeviceMemory memory; return &memory; }
IOMemoryMap *IODeviceMemory::map(IOOptionBits) { static IOMemoryMap map; return &map; }
OSDictionary *IOService::nameMatching(const char *) { static OSDictionary matching; return &matching; }
IOService *IOService::waitForMatchingService(OSDictionary *, uint64_t) { static IOService node; return &node; }
OSObject *IOService::getProperty(const char *) { static OSData data; return &data; }
IOLock *IOLockAlloc() { static IOLock one; one = {}; return &one; }
void IOLockLock(IOLock *l) { check(!l->held, "不能重复加锁"); l->held = true; }
void IOLockUnlock(IOLock *l) { check(l->held, "只放开持有的锁"); l->held = false; }
// 没有人叫醒，全靠自己醒来，而且系统把定时器推迟到允许的上限：这是最坏的情况
int IOLockSleepDeadline(IOLock *l, void *, uint64_t deadline, int) {
  IOLockUnlock(l);
  const uint64_t left = deadline > lcd.now ? deadline - lcd.now : 0, late = left / 8 < ms ? left / 8 : ms;
  lcd.advance(left + late + 20 * us);
  IOLockLock(l);
  return THREAD_TIMED_OUT;
}
void IOLockWakeup(IOLock *, void *, bool) {}
void IOLog(const char *, ...) {}
void IODelay(unsigned n) { lcd.spun += n * us; lcd.advance(n * us); }
void IOSleep(unsigned n) { lcd.advance(n * ms); }
uint64_t mach_absolute_time() { lcd.advance(100); return lcd.now; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) { *t = ns; }
void clock_interval_to_deadline(uint32_t n, uint32_t scale, uint64_t *t) { *t = lcd.now + static_cast<uint64_t>(n) * scale; }
void clock_delay_until(uint64_t) {}
void assert_wait(void *, int) {}
void clear_wait(thread_t, int) {}
void thread_block(thread_continue_t) {}
void thread_wakeup(void *) {}
thread_t current_thread() { return nullptr; }
kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *) { return KERN_SUCCESS; }
void thread_deallocate(thread_t) {}
bool PE_parse_boot_argn(const char *, void *value, int) { memcpy(value, &bootMode, sizeof bootMode); return true; }

IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithOptions(task_t, IOOptionBits, uint64_t, uint64_t) {
  static IOBufferMemoryDescriptor memory;
  memset(tables, 0, sizeof tables);
  return &memory;
}
uint64_t IOBufferMemoryDescriptor::getPhysicalSegment(uint64_t, IOByteCount *length, uint32_t) { *length = sizeof tables; return pool; }
void *IOBufferMemoryDescriptor::getBytesNoCopy() { return tables; }
bool smmuRefresh() {
  if (smmu.damage) *smmu.leaf(tables, window[2] + 4096 * 100) = 0;
  if (smmu.broken) return false;
  smmu.used.assign(tables, tables + tableWords);
  return true;
}

// ---- 驱动的其他部分和显示组件 ----
extern "C" {
volatile uint32_t native_legacy_direct[14];
void native_legacy_direct_snapshot(void) {}
void gts7l_color_start(volatile uint32_t *, uint32_t) {}
void gts7l_display_frame_shown(void) {}
void gts7l_smmu_lock(void) {}
void gts7l_smmu_unlock(void) {}
int native_dpu_register_backend(const NativeDpuBackendOps *given) { ops = given; return 0; }
void native_legacy_gpu_complete(void *, int status) { if (status) component.failed++; else component.completed++; }
IOMemoryDescriptor *component_gop_handoff_memory(void) { return nullptr; }
IOReturn component_gop_handoff_call(uint32_t method, task_t, const void *in, size_t, void *out, size_t) {
  if (method == NGP_METHOD_WAIT_SWAP) {
    if (!component.offered) return kIOReturnTimeout;
    const NGPSwap swap = {component.sequence, 0, 0, 6400, 1600, 2560, NGP_BGRX8888, 1};
    memcpy(out, &swap, sizeof swap);
    return kIOReturnSuccess;
  }
  NGPComplete done;
  memcpy(&done, in, sizeof done);
  const bool accepted = component.offered && done.sequence == component.sequence && !component.refuse;
  component.offered = false;
  if (!accepted) return kIOReturnBadArgument;
  gts7l_gpu_copy_complete(&display, static_cast<int>(done.status));
  return kIOReturnSuccess;
}
}

// 复核里的情况：每行的长度不对，换成引导程序的那一块，并且记下来
void rows() {
  boot(3);
  for (uint32_t row : {1u, 6396u, 6399u, 6401u}) {
    present(window[0]);
    settleAll();
    const uint64_t before = unusable;
    present(window[0], row);
    settleAll();
    check(lcd.scanning == base && unusable == before + 1, "不显示每行长度不对的画面");
  }
  present(window[0]);
  settleAll();
  check(lcd.scanning == window[0], "下一帧正常");
}

int main() {
  steady();
  rows();
  parity();
  refusals();
  replaced();
  frozen();
  statistics();
  vacating();
  unsynced();
  cornered();
  overlaps();
  mixed();
  printf("%u 项检查，%u 项失败\n", checks, failures);
  return failures != 0;
}
