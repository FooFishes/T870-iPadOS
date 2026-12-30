#include "Link.h"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t connection;
static struct camera_info info;
static uint64_t buffers[CAMERA_BUFFERS];
static bool ready;
static uint32_t parts;

static bool ask(struct camera_info *answer) {
  size_t size = sizeof(*answer);
  return !IOConnectCallMethod(connection, CAMERA_INFO, NULL, 0, NULL, 0, NULL, NULL, answer, &size) && size == sizeof(*answer) && answer->abi == CAMERA_ABI &&
         answer->streams <= CAMERA_STREAMS;
}

static bool open_service(void) {
  const io_object_t service = IOServiceGetMatchingService(0, IOServiceMatching("AppleH13CamIn"));
  if (!service) return false;
  const int error = IOServiceOpen(service, mach_task_self_, 0, &connection);
  IOObjectRelease(service);
  if (error) return false;
  if (!ask(&info)) {
    IOServiceClose(connection);
    return false;
  }
  __atomic_store_n(&parts, info.parts, __ATOMIC_RELAXED);
  return true;
}

bool link_open(void) {
  pthread_mutex_lock(&lock);
  // 失败不能记住：mediaserverd 可能比内核里的服务先准备好，记住了就要等到它重新启动
  if (!ready) ready = open_service();
  const bool open = ready;
  pthread_mutex_unlock(&lock);
  return open;
}

const struct camera_info *link_info(void) { return &info; }

uint32_t link_parts(bool again) {
  struct camera_info now;
  pthread_mutex_lock(&lock);
  if (again && ready && ask(&now)) __atomic_store_n(&parts, now.parts, __ATOMIC_RELAXED);
  pthread_mutex_unlock(&lock);
  return __atomic_load_n(&parts, __ATOMIC_RELAXED);
}

// 这一行最近出现了多少次。只记住最近的 128 种
static uint32_t repeats(const char *text) {
  static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
  static struct { uint64_t hash; uint32_t count; } recent[128];
  static uint32_t oldest;
  uint64_t hash = 14695981039346656037ull;             // FNV-1a
  for (; *text; text++) hash = (hash ^ (uint8_t)*text) * 1099511628211ull;
  uint32_t i = 0;
  pthread_mutex_lock(&mutex);
  while (i < 128 && recent[i].hash != hash) i++;
  if (i == 128) { i = oldest++ % 128; recent[i].hash = hash; recent[i].count = 0; }
  const uint32_t count = ++recent[i].count;
  pthread_mutex_unlock(&mutex);
  return count;
}

static bool write_line(const char *format, __builtin_va_list list, uint64_t important) {
  char text[CAMERA_LOG_BYTES];
  int length = vsnprintf(text, sizeof(text) - 16, format, list);
  if (length <= 0 || !link_open()) return false;
  if (length > (int)sizeof(text) - 17) length = sizeof(text) - 17;
  const uint32_t count = repeats(text);
  if (count & (count - 1)) return false;
  if (count > 1) length += snprintf(text + length, 16, " (x%u)", count);
  IOConnectCallMethod(connection, CAMERA_LOG, &important, 1, text, (size_t)length, NULL, NULL, NULL, NULL);
  return true;
}
bool link_log(const char *format, ...) {
  __builtin_va_list list;
  __builtin_va_start(list, format);
  const bool written = write_line(format, list, 0);
  __builtin_va_end(list);
  return written;
}
bool link_error(const char *format, ...) {
  __builtin_va_list list;
  __builtin_va_start(list, format);
  const bool written = write_line(format, list, 1);
  __builtin_va_end(list);
  return written;
}

int link_start(uint32_t stream, uint32_t *number) {
  const uint64_t which = stream;
  uint64_t given = 0;
  uint32_t count = 1;
  const int error = IOConnectCallMethod(connection, CAMERA_START, &which, 1, NULL, 0, &given, &count, NULL, NULL);
  *number = (uint32_t)given;
  return error;
}
void link_stop(uint32_t number) {
  const uint64_t value = number;
  IOConnectCallMethod(connection, CAMERA_STOP, &value, 1, NULL, 0, NULL, NULL, NULL, NULL);
}
int link_wait(uint32_t number, struct camera_frame *frame) {
  const uint64_t value = number;
  size_t size = sizeof(*frame);
  return IOConnectCallMethod(connection, CAMERA_WAIT, &value, 1, NULL, 0, NULL, NULL, frame, &size);
}
void link_done(uint32_t number) {
  const uint64_t value = number;
  IOConnectCallMethod(connection, CAMERA_DONE, &value, 1, NULL, 0, NULL, NULL, NULL, NULL);
}
void link_exposure(uint32_t number, uint32_t lines, uint32_t gain, uint32_t rate) {
  const uint64_t values[4] = {number, lines, gain, rate};
  IOConnectCallMethod(connection, CAMERA_EXPOSURE, values, 4, NULL, 0, NULL, NULL, NULL, NULL);
}

// 内核在 CAMERA_START 之后才有缓冲区，第一次用到时再映射
const uint8_t *link_buffer(uint32_t index) {
  if (index >= CAMERA_BUFFERS) return NULL;
  uint64_t size = 0;
  if (!buffers[index] && IOConnectMapMemory64(connection, index, mach_task_self_, &buffers[index], &size, 1)) {
    link_error("map buffer %u failed", index);
    buffers[index] = 0;
  }
  return (const uint8_t *)buffers[index];
}
