#include "CameraService.h"
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>

extern "C" void proc_selfname(char *buffer, int size);

namespace {
const CameraSource *source;
camera_info info;
IOLock *frameLock;                        // 保护下面的状态。等画面的线程在 latest 上睡眠
IOBufferMemoryDescriptor *buffers[CAMERA_BUFFERS];
camera_frame latest;                 // sequence 为 0 表示还没有
uint32_t taken, dropped;             // 插件已经取走的编号；没有被取走就被新画面替换的数量
int held = -1;                       // 插件正在读的缓冲区
bool streaming;
volatile bool wasLive;               // 用过真正的镜头，见 gts7l_camera_was_live
OSObject *owner;                     // 正在使用相机的客户端
uint32_t lines;                      // 插件写进日志的行数，防止它把日志写满
constexpr uint32_t lineLimit = 2000;

uint32_t largestBuffer() {
  uint32_t most = 0;
  for (uint32_t i = 0; i < info.streams; i++) most = max(most, info.stream[i].buffer_bytes);
  return most;
}

IOReturn start(OSObject *client, uint32_t stream) {
  if (stream >= info.streams) return kIOReturnBadArgument;
  IOLockLock(frameLock);
  IOReturn result = kIOReturnExclusiveAccess;
  if (!streaming) {
    result = camera_allocate(buffers, largestBuffer()) ? kIOReturnSuccess : kIOReturnNoMemory;
    if (!result) { latest = {}; taken = dropped = 0; held = -1; streaming = true; owner = client; }
  }
  IOLockUnlock(frameLock);
  if (result) return result;
  if (source == &sensorCamera) wasLive = true;
  result = source->start(stream, buffers);
  LOG("camera %u started: %x", stream, result);
  if (result) { IOLockLock(frameLock); streaming = false; owner = nullptr; IOLockUnlock(frameLock); }
  return result;
}

void stop(OSObject *client) {
  IOLockLock(frameLock);
  const bool mine = streaming && owner == client;
  if (mine) streaming = false;
  IOLockWakeup(frameLock, &latest, false);
  IOLockUnlock(frameLock);
  if (!mine) return;
  source->stop();
  IOLockLock(frameLock);
  LOG("camera stopped after %u frames, %u dropped", latest.sequence, dropped);
  owner = nullptr;
  IOLockUnlock(frameLock);
}

IOReturn waitFrame(camera_frame *out) {
  uint64_t deadline;
  clock_interval_to_deadline(1, kSecondScale, &deadline);
  IOLockLock(frameLock);
  held = -1;
  while (streaming && latest.sequence == taken)
    if (IOLockSleepDeadline(frameLock, &latest, deadline, THREAD_ABORTSAFE) != THREAD_AWAKENED) break;
  const bool fresh = streaming && latest.sequence != taken;
  if (fresh) {
    taken = latest.sequence;
    held = static_cast<int>(latest.buffer);
    *out = latest;
    out->dropped = dropped;
  }
  const bool on = streaming;
  IOLockUnlock(frameLock);
  return fresh ? kIOReturnSuccess : on ? kIOReturnTimeout : kIOReturnNotOpen;
}
}  // namespace

bool camera_allocate(IOBufferMemoryDescriptor *list[CAMERA_BUFFERS], uint32_t bytes) {
  for (int i = 0; i < CAMERA_BUFFERS; i++) {
    if (list[i]) continue;
    list[i] = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryKernelUserShared, round_page(bytes), PAGE_SIZE);
    if (!list[i]) return false;
    bzero(list[i]->getBytesNoCopy(), list[i]->getLength());
  }
  return true;
}

int camera_next_buffer(int busy) {
  IOLockLock(frameLock);
  int found = -1;
  for (int i = 0; i < CAMERA_BUFFERS && found < 0; i++)
    if (i != held && i != busy && !(latest.sequence && static_cast<int>(latest.buffer) == i)) found = i;
  IOLockUnlock(frameLock);
  return found;                      // 四个缓冲区最多占用三个，总能找到
}

void camera_frame_done(uint32_t buffer, uint64_t hostTime, uint32_t exposure, uint32_t gain, uint32_t rowBytes) {
  IOLockLock(frameLock);
  if (latest.sequence != taken) dropped++;
  latest = {hostTime, latest.sequence + 1, buffer, exposure, gain, 0, rowBytes};
  IOLockWakeup(frameLock, &latest, false);
  IOLockUnlock(frameLock);
}

class Gts7lCameraClient : public IOUserClient {
  OSDeclareDefaultStructors(Gts7lCameraClient)
public:
  IOReturn clientClose() override { ::stop(this); terminate(); return kIOReturnSuccess; }
  IOReturn clientDied() override { return clientClose(); }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) override {
    switch (selector) {
    case CAMERA_LOG: {
      if (!a->structureInput || !a->structureInputSize || a->structureInputSize >= CAMERA_LOG_BYTES) return kIOReturnBadArgument;
      char text[CAMERA_LOG_BYTES];
      const uint32_t size = a->structureInputSize, n = OSIncrementAtomic(&lines);
      if (n >= lineLimit) return kIOReturnSuccess;
      memcpy(text, a->structureInput, size);
      text[size] = 0;
      for (uint32_t i = 0; i < size; i++) if (text[i] < 32 || text[i] > 126) text[i] = '?';
      IOLog("camera plug-in: %.235s\n", text);           // 内核日志一行最多 256 字节，超出时连换行也会丢，后面的内容就接在同一行上
      if (n == lineLimit - 1) LOG("the plug-in wrote %u lines, no more", lineLimit);
      return kIOReturnSuccess;
    }
    case CAMERA_INFO:
      if (!a->structureOutput || a->structureOutputSize != sizeof(info)) return kIOReturnBadArgument;
      memcpy(a->structureOutput, &info, sizeof(info));
      return kIOReturnSuccess;
    case CAMERA_START:
      return a->scalarInputCount == 1 ? ::start(this, static_cast<uint32_t>(a->scalarInput[0])) : kIOReturnBadArgument;
    case CAMERA_STOP:
      ::stop(this);
      return kIOReturnSuccess;
    case CAMERA_WAIT: {
      if (owner != this) return kIOReturnNotOpen;
      if (!a->structureOutput || a->structureOutputSize != sizeof(camera_frame)) return kIOReturnBadArgument;
      camera_frame frame = {};
      const IOReturn result = waitFrame(&frame);
      memcpy(a->structureOutput, &frame, sizeof(frame));
      return result;
    }
    case CAMERA_EXPOSURE:
      if (owner != this || a->scalarInputCount != 2 || a->scalarInput[0] > 0xffff || a->scalarInput[1] > 0xffff) return kIOReturnBadArgument;
      source->exposure(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]));
      return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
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

bool camera_publish(const CameraSource *wanted) {
  if (source) return false;
  frameLock = IOLockAlloc();
  auto *service = OSTypeAlloc(AppleH13CamIn);
  if (!frameLock || !service || !service->init()) return false;
  source = wanted;
  info.abi = CAMERA_ABI;
  source->describe(&info);
  PE_parse_boot_argn("gts7l-camera-video", &info.video, sizeof(info.video));
  if (info.streams) describeHardware();
  if (info.video) nameChip();
  // 沙盒只允许 mediaserverd 打开苹果的相机服务，这个名字的服务在它的名单之外（IOUserClient.cpp 的 native_sandbox_grant）
  // 测试程序（check/Check.c）也要打开它，用来写日志
  unsigned check = 0;
  PE_parse_boot_argn("gts7l-camera-check", &check, sizeof(check));
  service->setProperty("NativeSandboxGrantProcess", check ? "mediaserverd,sleepd" : "mediaserverd");
  service->setProperty("FirmwareLoaded", kOSBooleanTrue);
  if (!service->attach(IOService::getResourceService()) || !service->start(IOService::getResourceService())) return false;
  service->registerService();
  LOG("%s published, %u cameras", source->name, info.streams);
  for (uint32_t i = 0; i < info.streams; i++)
    LOG("camera %u: sensor %x, position %u, %ux%u, row %u bytes, bayer %u", i, info.stream[i].sensor, info.stream[i].position, info.stream[i].width,
        info.stream[i].height, info.stream[i].row_bytes, info.stream[i].bayer);
  return true;
}

// 自动截图（Gts7lDisplay/Screenshot.cpp）用它决定能不能存
extern "C" bool gts7l_camera_was_live(void) { return wasLive; }
