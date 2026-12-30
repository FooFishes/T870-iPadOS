#include "Link.h"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t connection;
static struct camera_info info;
static uint64_t buffers[CAMERA_BUFFERS];
static bool tried, ready;

static bool open_service(void) {
  const io_object_t service = IOServiceGetMatchingService(0, IOServiceMatching("AppleH13CamIn"));
  if (!service) return false;
  const int error = IOServiceOpen(service, mach_task_self_, 0, &connection);
  IOObjectRelease(service);
  if (error) return false;
  size_t size = sizeof(info);
  if (IOConnectCallMethod(connection, CAMERA_INFO, NULL, 0, NULL, 0, NULL, NULL, &info, &size) || size != sizeof(info) || info.abi != CAMERA_ABI ||
      info.streams > CAMERA_STREAMS) {
    IOServiceClose(connection);
    return false;
  }
  return true;
}

bool link_open(void) {
  pthread_mutex_lock(&lock);
  if (!tried) { tried = true; ready = open_service(); }
  pthread_mutex_unlock(&lock);
  return ready;
}

const struct camera_info *link_info(void) { return &info; }

void link_log(const char *format, ...) {
  char text[CAMERA_LOG_BYTES];
  __builtin_va_list list;
  __builtin_va_start(list, format);
  const int length = vsnprintf(text, sizeof(text), format, list);
  __builtin_va_end(list);
  if (length > 0 && link_open()) IOConnectCallMethod(connection, CAMERA_LOG, NULL, 0, text, (size_t)length < sizeof(text) ? (size_t)length : sizeof(text) - 1, NULL, NULL, NULL, NULL);
}

int link_start(uint32_t stream) {
  const uint64_t which = stream;
  return IOConnectCallMethod(connection, CAMERA_START, &which, 1, NULL, 0, NULL, NULL, NULL, NULL);
}
void link_stop(void) { IOConnectCallMethod(connection, CAMERA_STOP, NULL, 0, NULL, 0, NULL, NULL, NULL, NULL); }
int link_wait(struct camera_frame *frame) {
  size_t size = sizeof(*frame);
  return IOConnectCallMethod(connection, CAMERA_WAIT, NULL, 0, NULL, 0, NULL, NULL, frame, &size);
}
void link_exposure(uint32_t lines, uint32_t gain) {
  const uint64_t values[2] = {lines, gain};
  IOConnectCallMethod(connection, CAMERA_EXPOSURE, values, 2, NULL, 0, NULL, NULL, NULL, NULL);
}

// 内核在 CAMERA_START 之后才有缓冲区，第一次用到时再映射
const uint8_t *link_buffer(uint32_t index) {
  if (index >= CAMERA_BUFFERS) return NULL;
  uint64_t size = 0;
  if (!buffers[index] && IOConnectMapMemory64(connection, index, mach_task_self_, &buffers[index], &size, 1)) {
    link_log("map buffer %u failed", index);
    buffers[index] = 0;
  }
  return (const uint8_t *)buffers[index];
}
