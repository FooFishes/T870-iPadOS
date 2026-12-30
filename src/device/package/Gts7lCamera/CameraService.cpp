#include "CameraService.h"
#include "Turns.h"
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>

extern "C" void proc_selfname(char *buffer, int size);

namespace {
const CameraSource *source;
camera_info info;
uint32_t usableParts;                 // 见 camera_info 的 parts。挂载分区的线程写，可能早于也可能晚于公布服务，所以不放在 info 里
void (*partsUnknown)();               // 其中有读不出来的，下次有人问时再看一次。见 camera_set_parts
IOLock *frameLock;                        // 保护下面的状态。等画面的线程在 latest 上睡眠
IOBufferMemoryDescriptor *buffers[CAMERA_BUFFERS];
camera_frame latest;                 // sequence 为 0 表示还没有
uint32_t taken, dropped;             // 插件已经取走的编号；没有被取走就被新画面替换的数量
lease lent;                          // 插件正在读的缓冲区，见 Turns.h
turns turn;                          // 谁在使用，见 Turns.h。状态改变时，以及画面归还时，唤醒在 turn 上睡眠的线程
bool failed;                         // 画面的来源已经放弃
volatile bool wasLive;               // 用过真正的镜头，见 gts7l_camera_was_live
uint32_t lines;                      // 插件写进日志的行数，防止它把日志写满
constexpr uint32_t lineLimit = 2000, ordinaryLines = 1700;        // 剩下的留给要紧的行

uint32_t largestBuffer() {
  uint32_t most = 0;
  for (uint32_t i = 0; i < info.streams; i++) most = max(most, info.stream[i].buffer_bytes);
  return most;
}

// 启动和停止都要几十毫秒，做的时候放开锁，所以先在 turn 里登记，别人看到之后会等
void changed() {
  IOLockWakeup(frameLock, &turn, false);
  IOLockWakeup(frameLock, &latest, false);
}

// 调用时持有 frameLock。number 为 0：这个连接不在了
void giveBack(OSObject *client, uint32_t number) {
  if (lease_return(&lent, client, number)) IOLockWakeup(frameLock, &turn, false);
}

// closed 由调用者的连接持有，关闭之后不再接受启动，否则没有人来停止
IOReturn start(OSObject *client, const bool *closed, uint32_t stream, uint64_t *number) {
  if (stream >= info.streams) return kIOReturnBadArgument;
  IOLockLock(frameLock);
  turn_answer answer = TURN_NO;
  while (!*closed && (answer = turn_start(&turn, client)) == TURN_WAIT)
    if (IOLockSleep(frameLock, &turn, THREAD_ABORTSAFE) != THREAD_AWAKENED) break;
  if (answer != TURN_GO) {
    const bool gone = *closed;
    IOLockUnlock(frameLock);
    return gone ? kIOReturnNotOpen : answer == TURN_WAIT ? kIOReturnAborted : kIOReturnExclusiveAccess;
  }
  *number = turn.number;
  // 上一次采集停下时，插件可能正在转换最后一张画面，几十毫秒之后才归还。启动会清空缓冲区，所以要等
  uint64_t deadline;
  clock_interval_to_deadline(1, kSecondScale, &deadline);
  while (lent.number && !*closed)
    if (IOLockSleepDeadline(frameLock, &turn, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
  IOReturn result = *closed ? kIOReturnNotOpen : kIOReturnSuccess;
  if (!result && lent.number) { LOG("buffer %d of capture %u is NOT given back, not starting", lent.buffer, lent.number); result = kIOReturnBusy; }
  latest = {};
  taken = dropped = 0;
  failed = false;
  if (!result && !camera_allocate(buffers, largestBuffer())) result = kIOReturnNoMemory;
  IOLockUnlock(frameLock);
  if (!result) {
    if (source == &sensorCamera) wasLive = true;
    result = source->start(stream, buffers);
  }
  LOG("camera %u started: %x, number %llu", stream, result, *number);
  IOLockLock(frameLock);
  turn_started(&turn, !result);
  changed();
  IOLockUnlock(frameLock);
  return result;
}

// 返回时，这次采集已经完全停下
IOReturn stop(OSObject *client, uint32_t number) {
  IOLockLock(frameLock);
  turn_answer answer;
  while ((answer = turn_stop(&turn, client, number)) == TURN_WAIT) IOLockSleep(frameLock, &turn, THREAD_UNINT);
  if (answer == TURN_GO) IOLockWakeup(frameLock, &latest, false);          // 正在等画面的线程马上返回
  IOLockUnlock(frameLock);
  if (answer != TURN_GO) return kIOReturnSuccess;
  source->stop();
  IOLockLock(frameLock);
  // dropped 里也有最后一次读取之后又被盖掉的，分开写：前面的是插件来不及读，后面的只是因为停止
  const uint32_t after = latest.sequence - taken, before = dropped - (after ? after - 1 : 0);
  LOG("camera stopped after %u frames: %u read, %u replaced before they were read, %u after the last one read, number %u", latest.sequence, taken - before, before, after, turn.number);
  turn_stopped(&turn);
  changed();
  IOLockUnlock(frameLock);
  return kIOReturnSuccess;
}

IOReturn waitFrame(OSObject *client, uint32_t number, camera_frame *out) {
  uint64_t deadline;
  clock_interval_to_deadline(1, kSecondScale, &deadline);
  IOLockLock(frameLock);
  giveBack(client, number);
  // 睡眠时可能已经换成别的采集，所以每次醒来都重新核对，不是自己的就不碰下面的状态
  while (turn_running(&turn, client, number) && latest.sequence == taken && !failed)
    if (IOLockSleepDeadline(frameLock, &latest, deadline, THREAD_ABORTSAFE) != THREAD_AWAKENED) break;
  const bool on = turn_running(&turn, client, number), fresh = on && latest.sequence != taken, over = failed;
  if (fresh) {
    taken = latest.sequence;
    lease_give(&lent, client, number, static_cast<int>(latest.buffer));
    *out = latest;
    out->dropped = dropped;
  }
  IOLockUnlock(frameLock);
  return fresh ? kIOReturnSuccess : !on ? kIOReturnNotOpen : over ? kIOReturnNotResponding : kIOReturnTimeout;
}

IOReturn setExposure(OSObject *client, uint32_t number, uint32_t exposureLines, uint32_t gain, uint32_t rate) {
  IOLockLock(frameLock);
  const bool on = turn_running(&turn, client, number);
  if (on) source->exposure(exposureLines, gain, rate);                     // 只记下数值，不访问硬件
  IOLockUnlock(frameLock);
  return on ? kIOReturnSuccess : kIOReturnNotOpen;
}
}  // namespace

bool camera_allocate(IOBufferMemoryDescriptor *list[CAMERA_BUFFERS], uint32_t bytes) {
  bool added[CAMERA_BUFFERS] = {};
  for (int i = 0; i < CAMERA_BUFFERS; i++) {
    if (list[i]) continue;
    list[i] = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryKernelUserShared, round_page(bytes), PAGE_SIZE);
    if (!list[i]) {
      while (i--) if (added[i]) OSSafeReleaseNULL(list[i]);                // 一套不完整的缓冲区用不上，却占着几十兆
      return false;
    }
    added[i] = true;
    bzero(list[i]->getBytesNoCopy(), list[i]->getLength());
  }
  return true;
}

int camera_next_buffer(int busy) {
  IOLockLock(frameLock);
  int found = -1;
  const int held = lent.number ? lent.buffer : -1;
  for (int i = 0; i < CAMERA_BUFFERS && found < 0; i++)
    if (i != held && i != busy && !(latest.sequence && static_cast<int>(latest.buffer) == i)) found = i;
  IOLockUnlock(frameLock);
  return found;                      // 四个缓冲区最多占用三个，总能找到
}

void camera_frame_done(uint32_t buffer, uint64_t hostTime, uint32_t exposure, uint32_t gain, uint32_t rowBytes, uint32_t leastNs, uint32_t mostNs) {
  IOLockLock(frameLock);
  if (latest.sequence != taken) dropped++;
  latest = {hostTime, latest.sequence + 1, buffer, exposure, gain, 0, rowBytes, leastNs, mostNs};
  IOLockWakeup(frameLock, &latest, false);
  IOLockUnlock(frameLock);
}

void camera_source_failed() {
  IOLockLock(frameLock);
  failed = true;
  IOLockWakeup(frameLock, &latest, false);
  IOLockUnlock(frameLock);
}

class Gts7lCameraClient : public IOUserClient {
  OSDeclareDefaultStructors(Gts7lCameraClient)
  bool closed = false;                                   // 由 frameLock 保护
public:
  IOReturn clientClose() override {
    IOLockLock(frameLock);
    closed = true;
    changed();                                           // 还在排队等启动的线程不用再等
    IOLockUnlock(frameLock);
    ::stop(this, 0);
    IOLockLock(frameLock);
    giveBack(this, 0);
    IOLockUnlock(frameLock);
    terminate();
    return kIOReturnSuccess;
  }
  IOReturn clientDied() override { return clientClose(); }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) override {
    switch (selector) {
    case CAMERA_LOG: {
      if (!a->structureInput || !a->structureInputSize || a->structureInputSize >= CAMERA_LOG_BYTES) return kIOReturnBadArgument;
      char text[CAMERA_LOG_BYTES];
      const uint32_t size = a->structureInputSize;
      const bool important = a->scalarInputCount && a->scalarInput[0];
      if (__atomic_load_n(&lines, __ATOMIC_RELAXED) >= (important ? lineLimit : ordinaryLines)) return kIOReturnSuccess;
      const uint32_t n = static_cast<uint32_t>(OSIncrementAtomic(&lines));
      memcpy(text, a->structureInput, size);
      text[size] = 0;
      for (uint32_t i = 0; i < size; i++) if (text[i] < 32 || text[i] > 126) text[i] = '?';
      IOLog("camera plug-in: %.235s\n", text);           // 内核日志一行最多 256 字节，超出时连换行也会丢，后面的内容就接在同一行上
      if (n == ordinaryLines - 1) LOG("the plug-in wrote %u lines, only important ones from here", ordinaryLines);
      return kIOReturnSuccess;
    }
    case CAMERA_INFO: {
      if (!a->structureOutput || a->structureOutputSize != sizeof(info)) return kIOReturnBadArgument;
      // 换成空的再调用，所以几个连接同时来问时只有一个去看，别的先得到现在的答案
      if (auto *again = __atomic_exchange_n(&partsUnknown, nullptr, __ATOMIC_ACQ_REL)) again();
      camera_info now = info;
      now.parts = __atomic_load_n(&usableParts, __ATOMIC_ACQUIRE);
      memcpy(a->structureOutput, &now, sizeof(now));
      return kIOReturnSuccess;
    }
    case CAMERA_START:
      if (a->scalarInputCount != 1 || a->scalarOutputCount != 1 || a->scalarInput[0] >= CAMERA_STREAMS) return kIOReturnBadArgument;
      return ::start(this, &closed, static_cast<uint32_t>(a->scalarInput[0]), a->scalarOutput);
    case CAMERA_STOP:
      return numbered(a, 1) ? ::stop(this, static_cast<uint32_t>(a->scalarInput[0])) : kIOReturnBadArgument;
    case CAMERA_WAIT: {
      if (!numbered(a, 1) || !a->structureOutput || a->structureOutputSize != sizeof(camera_frame)) return kIOReturnBadArgument;
      camera_frame frame = {};
      const IOReturn result = waitFrame(this, static_cast<uint32_t>(a->scalarInput[0]), &frame);
      memcpy(a->structureOutput, &frame, sizeof(frame));
      return result;
    }
    case CAMERA_EXPOSURE:
      if (!numbered(a, 4) || a->scalarInput[1] > 0xffff || a->scalarInput[2] > 0xffff || a->scalarInput[3] < 15000 || a->scalarInput[3] > 30000) return kIOReturnBadArgument;
      return setExposure(this, static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]), static_cast<uint32_t>(a->scalarInput[2]),
                         static_cast<uint32_t>(a->scalarInput[3]));
    case CAMERA_DONE:
      if (!numbered(a, 1)) return kIOReturnBadArgument;
      IOLockLock(frameLock);
      giveBack(this, static_cast<uint32_t>(a->scalarInput[0]));
      IOLockUnlock(frameLock);
      return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
  }
  // 第一个数是采集的编号，不能是 0（在 Turns.h 里表示任意一次）
  static bool numbered(const IOExternalMethodArguments *a, uint32_t count) {
    return a->scalarInputCount == count && a->scalarInput[0] && a->scalarInput[0] <= UINT32_MAX;
  }
  IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
    if (type >= CAMERA_BUFFERS) return kIOReturnBadArgument;
    IOLockLock(frameLock);
    IOBufferMemoryDescriptor *b = buffers[type];
    if (b) b->retain();
    IOLockUnlock(frameLock);
    if (!b) return kIOReturnNotReady;
    *options = kIOMapReadOnly;
    *memory = b;
    return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(Gts7lCameraClient, IOUserClient)

// 类名是约定的一部分：CMCapture 有一张表，写着每种苹果相机服务的类名对应哪个插件文件，AppleH13CamIn 对应 H13ISP.mediacapture。
// 这个型号自己的 AppleH9CamIn 不能用，那样系统会加载苹果自己的插件去找苹果的图像处理器
class AppleH13CamIn : public IOService {
  OSDeclareDefaultStructors(AppleH13CamIn)
public:
  IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *, IOUserClient **out) override {
    auto *client = OSTypeAlloc(Gts7lCameraClient);
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(task, security, type)) { client->release(); return kIOReturnBadArgument; }
    if (!client->attach(this)) { client->release(); return kIOReturnUnsupported; }
    if (!client->start(this)) { client->detach(this); client->release(); return kIOReturnUnsupported; }
    char name[33] = {};

    proc_selfname(name, sizeof(name));
    LOG("opened by %s", name);
    *out = client;
    return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(AppleH13CamIn, IOService)

// 系统按设备树判断有没有相机：MobileGestalt 的 still-camera 看 /arm-io/isp 有没有 camera-front 或 camera-rear 这两个属性，
// 没有时 SpringBoard 隐藏「相机」。设备树里不固定写它，只在相机可用时加上。这个节点只供查询，不会匹配任何驱动
static void describeHardware() {
  IORegistryEntry *bus = IORegistryEntry::fromPath("/arm-io", gIODTPlane), *old = IORegistryEntry::fromPath("/arm-io/isp", gIODTPlane);
  auto *node = bus && !old ? OSTypeAlloc(IORegistryEntry) : nullptr;
  bool placed = false;
  if (node && node->init()) {
    const uint32_t one = 1;
    node->setName("isp");   // 总的名字和设备树里的名字都是 isp。系统由它得出有没有前后镜头，并把旧的答案存在数据分区里，见 PluginFiles.cpp
    node->setProperty("name", const_cast<char *>("isp"), 4);
    for (uint32_t i = 0; i < info.streams; i++)
      node->setProperty(info.stream[i].position == CAMERA_FRONT ? "camera-front" : "camera-rear", const_cast<uint32_t *>(&one), sizeof(one));
    placed = node->attachToParent(bus, gIODTPlane);
  }
  LOG("camera entry in the device tree: %s", placed ? "added" : old ? "already there" : bus ? "failed" : "no /arm-io");
  OSSafeReleaseNULL(node);
  OSSafeReleaseNULL(old);
  OSSafeReleaseNULL(bus);
}

// 录像用的软件编码器（plugin/Encoder.c）先从 /arm-io 的 compatible 认芯片，没有这一项时它停在参数的中间，却照样编码。
// 名字不必是苹果的，它把不认识的当成新芯片。系统库里另外只有 MediaAnalysis 读这一项，不认识和没有对它是一样的
static void nameChip() {
  static const char chip[] = "qcom,sm8250-soc";
  IORegistryEntry *bus = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
  OSObject *old = bus ? bus->copyProperty("compatible") : nullptr;
  const bool named = bus && !old && bus->setProperty("compatible", const_cast<char *>(chip), sizeof(chip));
  LOG("chip name in the device tree: %s", named ? "added" : old ? "already there" : bus ? "failed" : "no /arm-io");
  OSSafeReleaseNULL(old);
  OSSafeReleaseNULL(bus);
}

void camera_set_parts(uint32_t parts, void (*again)()) {
  __atomic_store_n(&usableParts, parts, __ATOMIC_RELEASE);
  __atomic_store_n(&partsUnknown, again, __ATOMIC_RELEASE);
}

// 服务和锁都准备好之后才公布 source 和设备树里的记录，那以后不会再失败
bool camera_publish(const CameraSource *wanted) {
  if (source) return false;
  camera_info found = {};
  found.abi = CAMERA_ABI;
  wanted->describe(&found);
  // 没有镜头时不能登记：系统会以为有相机，应用打开后却什么也得不到
  if (!found.streams) { LOG("%s: no usable camera, nothing published", wanted->name); return false; }
  PE_parse_boot_argn("gts7l-camera-video", &found.video, sizeof(found.video));
  PE_parse_boot_argn("gts7l-camera-log", &found.log, sizeof(found.log));
  IOService *parent = IOService::getResourceService();
  IOLock *made = IOLockAlloc();
  auto *service = OSTypeAlloc(AppleH13CamIn);
  bool attached = false, ok = made && service && service->init();
  if (ok) {
    // 沙盒只允许 mediaserverd 打开苹果的相机服务，这个名字的服务在它的名单之外（IOUserClient.cpp 的 native_sandbox_grant）
    // 测试程序（check/Check.c）也要打开它，用来写日志
    unsigned check = 0;
    PE_parse_boot_argn("gts7l-camera-check", &check, sizeof(check));
    service->setProperty("NativeSandboxGrantProcess", check ? "mediaserverd,sleepd" : "mediaserverd");
    service->setProperty("FirmwareLoaded", kOSBooleanTrue);
    attached = service->attach(parent);
    ok = attached && service->start(parent);
  }
  if (!ok) {
    LOG("%s: the camera service does NOT start (%d, %d, %d), nothing published", wanted->name, made != nullptr, service != nullptr, attached);
    if (attached) service->detach(parent);
    OSSafeReleaseNULL(service);
    if (made) IOLockFree(made);
    return false;
  }
  info = found;
  frameLock = made;
  source = wanted;
  describeHardware();
  if (info.video) nameChip();
  service->registerService();
  LOG("%s published, %u cameras", source->name, info.streams);
  for (uint32_t i = 0; i < info.streams; i++)
    LOG("camera %u: sensor %x, position %u, %ux%u, row %u bytes, bayer %u", i, info.stream[i].sensor, info.stream[i].position, info.stream[i].width,
        info.stream[i].height, info.stream[i].row_bytes, info.stream[i].bayer);
  return true;
}

// 自动截图（Gts7lDisplay/Screenshot.cpp）用它决定能不能存
extern "C" bool gts7l_camera_was_live(void) { return wasLive; }
