// SPDX-License-Identifier: MIT
#include <IOKit/IOBufferMemoryDescriptor.h>
#include "../Common/Registers.h"
#include "../Gts7lGpu/SecureFirmware.h"
#include "../Gts7lPcie/Rpmh.h"
#include "AopMail.h"
#include "DspHardware.h"
#include "DspWords.h"

#define LOG(format, ...) IOLog("Gts7lDsp: " format "\n", ##__VA_ARGS__)

extern "C" IOReturn armcpu_spi_attach(uint32_t interrupt, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);

namespace dsp {
namespace {
// 设备树：smem@80900000；tcsr_mutex 的第 3 把锁；qcom,ipcc；qmp-aop
constexpr uint64_t sharedBase = 0x80900000, lockAddress = 0x1f43000, interruptBase = 0x408000, aopBase = 0xc300000;
constexpr uint32_t sharedBytes = 0x200000;
constexpr unsigned interruptNumber = 32 + 229, aopClient = 0;
enum : unsigned { Send = 0x0c, Receive = 0x10, Enable = 0x14, Clear = 0x1c };   // Linux 的 qcom-ipcc.c

Registers sharedWindow, lockWindow, interruptWindow, aop;
void (*whenArrived)(unsigned, unsigned);
IOLock *sharing, *powering;                      // powering：两颗处理器共用的供电请求和 powerUsers
Rpmh rpmh(1);                                    // PCIe 用 0 号请求组，这里用 1 号
bool powerReady;
aop_mail mail;
}  // namespace

struct smem shared;

// ---- 公共内存 ----

bool openShared() {
  if (shared.words) return true;
  if (!sharing) sharing = IOLockAlloc();
  if (!powering) powering = IOLockAlloc();
  LOG("shared memory: reading %llx", sharedBase);
  if (!sharing || !powering || !sharedWindow.adopt(mapPhysical(sharedBase, sharedBytes, 0))) { LOG("cannot map the shared memory"); return false; }
  struct smem found;
  const int problem = smem_open(&found, const_cast<volatile uint32_t *>(sharedWindow.base), sharedBytes);
  LOG("shared memory: version %u, %u items, partition table %x, check %d", found.version, found.items, found.partitions, problem);
  if (problem) return false;
  uint32_t hosts, size, used;
  for (unsigned i = 0; i < 20 && smem_partition(&found, i, &hosts, &size, &used); i++)
    LOG("shared memory: partition %u for %x and %x, %x bytes, %x used", i, hosts & 0xffff, hosts >> 16, size, used);
  shared = found;
  return true;
}
// 其他处理器也会在公共内存里新建内容，所以要先拿到硬件锁。写入自己的编号再读回来，相同就是拿到了
static bool takeLock() {
  if (!lockWindow.base && !lockWindow.adopt(mapPhysical(lockAddress & ~0xfffull, 0x1000, 0))) return false;
  for (unsigned i = 0; i < 1000; i++) {
    lockWindow.write(0, 1);
    if (lockWindow.read(0) == 1) return true;
    IODelay(100);
  }
  LOG("shared memory is locked by %x", lockWindow.read(0));
  return false;
}
volatile uint32_t *sharedItem(unsigned host, unsigned item, uint32_t size, bool create, uint32_t *length) {
  uint32_t at = 0, bytes = 0;
  if (!shared.words) return nullptr;
  if (smem_find(&shared, host, item, &at, &bytes) && bytes >= size) { if (length) *length = bytes; return shared.words + at / 4; }
  if (!create) return nullptr;
  IOLockLock(sharing);
  int result = -10;
  if (takeLock()) {
    result = smem_allocate(&shared, host, item, size, &at);
    lockWindow.write(0, 0);
  }
  IOLockUnlock(sharing);
  LOG("shared memory: item %u for %u, %u bytes: %d at %x", item, host, size, result, at);
  if (length) *length = size;
  return result > 0 ? shared.words + at / 4 : nullptr;
}

// ---- 中断 ----

static void interrupted(void *) {
  // 一次可能有几个，读到全 1 为止
  for (unsigned i = 0; i < 64; i++) {
    const uint32_t id = interruptWindow.read(Receive);
    if (id == 0xffffffff) return;
    interruptWindow.write(Clear, id);
    whenArrived(id >> 16, id & 0xffff);
  }
}
bool openInterrupts(void (*arrived)(unsigned, unsigned)) {
  if (interruptWindow.base) return true;
  LOG("interrupts: opening %llx", interruptBase);
  if (!interruptWindow.adopt(mapPhysical(interruptBase, 0x1000, 0))) return false;
  whenArrived = arrived;
  // 这里比中断控制器的驱动启动得早，它没准备好时等一会儿再登记
  IOReturn result = kIOReturnNotReady;
  for (unsigned i = 0; i < 60 && result == kIOReturnNotReady; i++) {
    if (i) IOSleep(500);
    result = armcpu_spi_attach(interruptNumber, false, interrupted, nullptr, nullptr, nullptr);
  }
  LOG("interrupts: number %u, result %x", interruptNumber, result);
  return result == kIOReturnSuccess;                      // 即使失败也能工作：线程另外会定时查看
}
void listen(unsigned client, unsigned signal) { if (interruptWindow.base) interruptWindow.write(Enable, client << 16 | signal); }
void kick(unsigned client, unsigned signal) { if (interruptWindow.base) interruptWindow.write(Send, client << 16 | signal); }

// ---- 供电 ----

static const char *const rails[2] = {"lmx.lvl", "lcx.lvl"};   // 存储器的电压不能低于逻辑电路，所以先升它
constexpr uint32_t wantedLevel = 384;                         // 设备树要求的最高档
// 传感器的供电要由应用处理器打开，SLPI 固件的请求表里没有“打开”。
// ldoc8：设备树接到 qcom,ssc。ldoa10：光线传感器 VEML3235，三星的 kona-sec-gts7l-grip-r00.dtsi 注明 LIGHT SENSOR VDD，
// 2.9 V 并且一直开着，平板自带的设备树数值相同。打开后真机上找到了它（v133）；gts7l-dsp-light=0 时不打开。
// ldoc10：固件里的 sensor_vdd，高通参考板的接法。本机的设备树里没有使用者，不知道接着什么，所以只读不写
static const struct { const char *name; uint32_t millivolts; } sensorRails[] = {{"ldoc8", 1800}, {"ldoa10", 2900}, {"ldoc10", 0}};

static unsigned powerUsers;

static bool openPower() { return powerReady || (powerReady = rpmh.start()); }

// 这两路供电按档位请求，写的是档位在表里的序号，表随命令数据库给出（Linux 的 rpmhpd.c）
static bool levelIndex(const char *name, uint32_t *address, uint32_t *index, uint32_t *level) {
  command_entry entry;
  if (!rpmh.find(name, &entry) || entry.length < 2) { LOG("power: %s is not in the command database", name); return false; }
  *address = entry.address;
  *index = *level = 0;
  for (uint32_t i = 0; 2 * i + 2 <= entry.length && i < 16; i++) {
    const uint32_t value = dsp_get16(entry.data + 2 * i);
    if (i && !value) break;
    *index = i;
    *level = value;
    if (value >= wantedLevel) break;
  }
  return true;
}
void logPower(const Facts &facts) {
  if (!openPower()) { LOG("power: no access"); return; }
  uint32_t address, index, level;
  // 这两路的当前档位不读：Linux 对它们只写不读，不知道电源管理处理器怎样回应
  for (const char *name : rails)
    if (levelIndex(name, &address, &index, &level)) LOG("power: %s at %05x, wanted index %u for level %u", name, address, index, level);
  if (facts.sensorSupply) logSensorSupply("before the start");
}
// 电压、开关、方式各是一个字，间隔 4 字节（Linux 的 qcom-rpmh-regulator.c）。第 31 位在我们自己写过之后才出现，
// 所以没有它的读数不是我们的请求。处理器启动前后各读一次，可以看出它有没有提出自己的请求
void logSensorSupply(const char *when) {
  for (const auto &rail : sensorRails) {
    command_entry entry;
    uint32_t now = 0, enabled = 0, mode = 0;
    if (!rpmh.find(rail.name, &entry)) { LOG("power: %s is not in the command database", rail.name); continue; }
    const bool ok = rpmh.read(entry.address, &now) && rpmh.read(entry.address + 4, &enabled) && rpmh.read(entry.address + 8, &mode);
    LOG("power: %s at %05x %s: %u mV, enabled %u, mode %u (%s, raw %08x %08x %08x)", rail.name, entry.address, when, now & 0xffff, enabled & 1, mode & 7, ok ? "read" : "read FAILED",
        now, enabled, mode);
  }
}
static bool openSensorRail(const char *name, uint32_t wanted) {
  command_entry entry;
  uint32_t millivolts = 0, enabled = 0;
  if (!rpmh.find(name, &entry) || !rpmh.read(entry.address, &millivolts) || !rpmh.read(entry.address + 4, &enabled)) { LOG("power: %s cannot be read", name); return false; }
  // 只在没有打开时才打开；电压已经是别的数值时不改，写进日志
  if (enabled & 1) { LOG("power: %s is already on at %u mV", name, millivolts & 0xffff); return true; }
  const RpmhCommand commands[2] = {{entry.address, wanted}, {entry.address + 4, 1}};
  const bool ok = rpmh.write(commands, 2);
  LOG("power: %s %u mV %s", name, wanted, ok ? "accepted" : "FAILED");
  return ok;
}
static bool tellAop(const Facts &facts, bool on) {
  if (!aop.base) {
    LOG("power controller: opening %llx", aopBase);
    if (!aop.adopt(mapPhysical(aopBase, 0x1000, 0))) return false;
    mail.context = nullptr;
    mail.read = [](void *, unsigned at) { return aop.read(at); };
    mail.write = [](void *, unsigned at, uint32_t value) { aop.write(at, value); };
    mail.kick = [](void *) { kick(aopClient, 0); };
    mail.rest = [](void *) { IOSleep(1); };
    LOG("power controller: marker %08x version %u, link %08x/%08x", aop.read(0), aop.read(4), aop.read(0xc), aop.read(0x24));
    const int problem = aop_mail_open(&mail);
    LOG("power controller: mailbox %d, %u bytes at %x", problem, mail.size, mail.offset);
    if (problem) { aop.release(); return false; }
  }
  char text[64];
  snprintf(text, sizeof text, "{class: image, res: load_state, name: %s, val: %s}", facts.name, on ? "on" : "off");
  const int problem = aop_mail_send(&mail, text);
  LOG("power controller: %s, result %d", text, problem);
  return !problem;
}
static bool requestHeld(const Facts &facts) {
  // 这条消息只让电源管理处理器知道，失败也继续
  tellAop(facts, true);
  for (const char *name : rails) {
    uint32_t address, index, level;
    if (!levelIndex(name, &address, &index, &level)) return false;
    const RpmhCommand command = {address, index};
    const bool ok = rpmh.write(&command, 1);
    LOG("power: %s index %u (level %u) %s", name, index, level, ok ? "accepted" : "FAILED");
    if (!ok) return false;
  }
  if (!facts.sensorSupply) return true;
  // 光线传感器没有电也不影响其他传感器，失败时继续
  uint32_t light = 1;
  PE_parse_boot_argn("gts7l-dsp-light", &light, sizeof light);
  if (light) openSensorRail(sensorRails[1].name, sensorRails[1].millivolts);
  return openSensorRail(sensorRails[0].name, sensorRails[0].millivolts);
}
static void releaseHeld(const Facts &facts) {
  // 两颗处理器共用这两路供电，都接管之后才撤销。传感器的供电一直保留
  if (!powerUsers || --powerUsers) { LOG("power: %s no longer needs our request, %u left", facts.name, powerUsers); return; }
  for (unsigned i = 2; i-- > 0;) {
    uint32_t address, index, level;
    if (!levelIndex(rails[i], &address, &index, &level)) return;
    const RpmhCommand command = {address, 0};
    LOG("power: %s released for %s, %s", rails[i], facts.name, rpmh.write(&command, 1) ? "accepted" : "FAILED");
  }
}
// 一颗正在请求时，另一颗可能刚好接管供电，两边不能交错
bool requestPower(const Facts &facts) {
  IOLockLock(powering);
  bool ok = openPower();
  if (ok) {
    powerUsers++;
    ok = requestHeld(facts);
    if (!ok) releaseHeld(facts);
  }
  IOLockUnlock(powering);
  return ok;
}
void releasePower(const Facts &facts) {
  IOLockLock(powering);
  releaseHeld(facts);
  IOLockUnlock(powering);
}

// ---- 安全世界 ----

// x0 返回 1 表示中途被打断，要带着 x6 继续；-12 表示正忙（Linux 的 qcom_scm-smc.c）
static int secureCall(uint32_t function, uint32_t types, uint64_t a, uint64_t b, uint64_t c, uint64_t *value) {
  for (unsigned attempt = 0;; attempt++) {
    register uint64_t x0 __asm__("x0") = function;
    register uint64_t x1 __asm__("x1") = types;
    register uint64_t x2 __asm__("x2") = a;
    register uint64_t x3 __asm__("x3") = b;
    register uint64_t x4 __asm__("x4") = c;
    register uint64_t x5 __asm__("x5") = 0;
    register uint64_t x6 __asm__("x6") = 0;
    register uint64_t x7 __asm__("x7") = 0;
    do {
      x1 = types; x2 = a; x3 = b; x4 = c; x5 = 0; x7 = 0;
      __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7) : :
                       "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory", "cc");
    } while (x0 == 1);
    const int status = static_cast<int>(x0);
    *value = x1;
    if (status != -12 || attempt == 20) return status;
    IOSleep(30);
  }
}

// 把各段写进保留内存并读回核对。返回后这块内存不再映射：交给安全世界之后，连读都会出错
static bool copyImage(const Facts &facts, const dsp_image &image) {
  IODeviceMemory *memory = IODeviceMemory::withRange(facts.region, facts.regionBytes);
  IOMemoryMap *map = memory ? memory->map(kIOMapWriteCombineCache) : nullptr;
  if (memory) memory->release();
  if (!map) { LOG("%s: cannot map %llx", facts.name, facts.region); return false; }
  auto *base = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
  uint32_t wrong = 0, copied = 0;
  const auto archive = static_cast<size_t>(facts.firmwareEnd - facts.firmware);
  for (int checking = 0; checking < 2; checking++) {
    for (uint32_t s = 0; s < image.count; s++) {
      const dsp_segment &segment = image.segments[s];
      uint32_t size = 0;
      const uint8_t *data = dsp_image_file(facts.firmware, archive, segment.file, &size);
      volatile uint32_t *to = base + segment.offset / 4;
      for (uint32_t at = 0; at < segment.room; at += 4) {
        uint32_t word = 0;
        if (at < segment.bytes) memcpy(&word, data + at, segment.bytes - at < 4 ? segment.bytes - at : 4);
        if (checking) wrong += to[at / 4] != word; else to[at / 4] = word;
      }
      if (!checking) copied += segment.bytes;
    }
    barrier();
  }
  map->unmap();
  map->release();
  barrier();
  LOG("%s: %u segments, %u bytes copied, %u words differ", facts.name, image.count, copied, wrong);
  return !wrong;
}

bool startProcessor(const Facts &facts) {
  const auto archive = static_cast<size_t>(facts.firmwareEnd - facts.firmware);
  uint32_t mdtBytes = 0, size = 0;
  const uint8_t *mdt = dsp_image_file(facts.firmware, archive, DSP_HEADER, &mdtBytes);
  dsp_image image;
  if (!mdt || !dsp_image_plan(mdt, mdtBytes, facts.regionBytes, &image)) { LOG("%s: no usable firmware (%zu bytes)", facts.name, archive); return false; }
  for (uint32_t i = 0; i < image.count; i++)
    if (image.segments[i].bytes && (!dsp_image_file(facts.firmware, archive, image.segments[i].file, &size) || size != image.segments[i].bytes)) {
      LOG("%s: segment %u is missing", facts.name, image.segments[i].file);
      return false;
    }
  uint64_t value = 0;
  int status = secureCall(secure_pas_function(SECURE_PAS_IS_SUPPORTED), secure_arguments(1, 0), facts.pas, 0, 0, &value);
  LOG("%s: secure world supports it: %d/%llx", facts.name, status, value);
  // 文件头和签名放在普通内存里，安全世界用完就不再需要
  const uint32_t room = (mdtBytes + PAGE_SIZE - 1) & ~static_cast<uint32_t>(PAGE_SIZE - 1);
  IOBufferMemoryDescriptor *metadata = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) | static_cast<IOOptionBits>(kIOMapWriteCombineCache), room, PAGE_SIZE);
  IOByteCount length = 0;
  const uint64_t physical = metadata ? metadata->getPhysicalSegment(0, &length, kIOMemoryMapperNone) : 0;
  if (!physical || length < mdtBytes) { LOG("%s: no memory", facts.name); OSSafeReleaseNULL(metadata); return false; }
  memcpy(metadata->getBytesNoCopy(), mdt, mdtBytes);
  barrier();
  LOG("%s: checking the signature", facts.name);
  status = secureCall(secure_pas_function(SECURE_PAS_INIT_IMAGE), secure_arguments(2, 1), facts.pas, physical, 0, &value);
  LOG("%s: signature %d/%llx", facts.name, status, value);
  bool ok = !status && !value;
  if (ok && image.relocatable) {
    status = secureCall(secure_pas_function(SECURE_PAS_MEM_SETUP), secure_arguments(3, 0), facts.pas, facts.region, image.extent, &value);
    LOG("%s: memory %llx+%x %d/%llx", facts.name, facts.region, image.extent, status, value);
    ok = !status && !value;
  }
  ok = ok && copyImage(facts, image);
  if (ok) {
    LOG("%s: starting", facts.name);
    status = secureCall(secure_pas_function(SECURE_PAS_AUTH_AND_RESET), secure_arguments(1, 0), facts.pas, 0, 0, &value);
    LOG("%s: started %d/%llx", facts.name, status, value);
    ok = !status && !value;
  }
  OSSafeReleaseNULL(metadata);
  return ok;
}
}  // namespace dsp
