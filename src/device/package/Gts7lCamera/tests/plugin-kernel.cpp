// plugin-test.c 的内核一侧：真的 CameraService.cpp 和合成彩条，插件经过这里打开它
#include "fakes/kernel.h"
#include "Gts7lCamera/CameraService.h"

std::atomic<int> fail_after{0}, locks{0}, objects{0}, memories{0};
IOService *IOService::registered;
static std::mutex mutex;
static std::vector<std::string> log;
extern "C" {
uint64_t mach_absolute_time(void) { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return static_cast<uint64_t>(t.tv_sec) * NSEC_PER_SEC + static_cast<uint64_t>(t.tv_nsec); }
void fake_log(const char *line) { if (getenv("SHOW")) fputs(line, stdout); std::lock_guard<std::mutex> hold(mutex); log.push_back(line); }
unsigned fake_argument(const char *name) { return !strcmp(name, "gts7l-camera-video"); }
void proc_selfname(char *name, int size) { snprintf(name, static_cast<size_t>(size), "test"); }

unsigned logged(const char *text) { std::lock_guard<std::mutex> hold(mutex); unsigned n = 0; for (auto &l : log) n += l.find(text) != std::string::npos; return n; }
bool last_line(const char *text, char *line, size_t size) {
  std::lock_guard<std::mutex> hold(mutex);
  for (size_t i = log.size(); i--;) if (log[i].find(text) != std::string::npos) { snprintf(line, size, "%s", log[i].c_str()); return true; }
  return false;
}
void nap(unsigned ms) { usleep(ms * 1000); }
void kernel_publish(void) { camera_publish(&syntheticCamera); }
void kernel_parts(uint32_t parts) { camera_set_parts(parts, nullptr); }
void kernel_break(void) { camera_source_failed(); }

static IOUserClient *port;
uint32_t IOServiceGetMatchingService(uint32_t, const void *matching) { static_cast<void>(matching); return IOService::registered ? 1 : 0; }
int IOServiceOpen(uint32_t, uint32_t, uint32_t, uint32_t *connection) { *connection = 1; return IOService::registered->newUserClient(nullptr, nullptr, 0, nullptr, &port); }
int IOServiceClose(uint32_t) { return port->clientClose(); }
int IOConnectCallMethod(uint32_t, uint32_t selector, const uint64_t *in, uint32_t inCount, const void *inData, size_t inBytes, uint64_t *out, uint32_t *outCount, void *outData, size_t *outBytes) {
  IOExternalMethodArguments a = {in, inCount, inData, static_cast<uint32_t>(inBytes), out, outCount ? *outCount : 0, outData, outBytes ? static_cast<uint32_t>(*outBytes) : 0};
  return port->externalMethod(selector, &a, nullptr, nullptr, nullptr);
}
int IOConnectMapMemory64(uint32_t, uint32_t type, uint32_t, uint64_t *address, uint64_t *size, uint32_t) {
  IOOptionBits options = 0;
  IOMemoryDescriptor *memory = nullptr;
  const int error = port->clientMemoryForType(type, &options, &memory);
  if (error) return error;
  auto *buffer = static_cast<IOBufferMemoryDescriptor *>(memory);
  *address = reinterpret_cast<uint64_t>(buffer->getBytesNoCopy());
  *size = buffer->getLength();
  return 0;
}
}
const CameraSource sensorCamera = {};
