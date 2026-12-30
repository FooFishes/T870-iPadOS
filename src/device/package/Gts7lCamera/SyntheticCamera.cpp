// 合成的画面。没有传感器也能测试插件、系统和应用；模拟器里只有它
#include "CameraService.h"
#include "Pattern.h"
#include <kern/clock.h>
#include <kern/thread.h>

namespace {
constexpr uint32_t width = 960, height = 720, period = 33;
camera_stream shape;
IOBufferMemoryDescriptor *const *memory;
IOLock *lock;
bool running, finished = true;
uint32_t exposureLines = 1000, exposureGain = 32;

void describe(camera_info *info) {
  // 数值取接近真实镜头的，照片信息里会出现
  shape = {CAMERA_BACK, 0, width, height, width / 4 * 5, width / 4 * 5 * height, CAMERA_GRBG, 64, 40000, 833, 4, 800, 512, 3500, 1000, 200};
  info->streams = 2;
  info->stream[0] = info->stream[1] = shape;
  info->stream[1].position = CAMERA_FRONT;
}

void draw(void *, wait_result_t) {
  const pattern_format format = {width, height, shape.row_bytes, shape.bayer, shape.black_level};
  uint32_t tick = 0;
  IOLockLock(lock);
  while (running) {
    const uint32_t lines = exposureLines, gain = exposureGain;
    IOLockUnlock(lock);
    uint64_t next;
    clock_interval_to_deadline(period, kMillisecondScale, &next);
    const int buffer = camera_next_buffer(-1);
    if (buffer >= 0) {
      const uint64_t now = mach_absolute_time();
      // 200 行、1 倍增益时是标准亮度，自动曝光应当停在附近
      pattern_draw(&format, tick++, min(static_cast<uint64_t>(lines) * gain * 256 / (200 * 32), 4096), static_cast<uint8_t *>(memory[buffer]->getBytesNoCopy()));
      camera_frame_done(static_cast<uint32_t>(buffer), now, lines, gain, shape.row_bytes);
    }
    IOLockLock(lock);
    if (running) IOLockSleepDeadline(lock, &running, next, THREAD_UNINT);
  }
  finished = true;
  IOLockWakeup(lock, &finished, false);
  IOLockUnlock(lock);
}

IOReturn start(uint32_t, IOBufferMemoryDescriptor *const buffers[CAMERA_BUFFERS]) {
  if (!lock && !(lock = IOLockAlloc())) return kIOReturnNoMemory;
  memory = buffers;
  running = true;
  finished = false;
  thread_t thread;
  if (kernel_thread_start(draw, nullptr, &thread) != KERN_SUCCESS) { running = false; finished = true; return kIOReturnNoResources; }
  thread_deallocate(thread);
  return kIOReturnSuccess;
}

void stop() {
  IOLockLock(lock);
  running = false;
  IOLockWakeup(lock, &running, false);
  while (!finished) IOLockSleep(lock, &finished, THREAD_UNINT);
  IOLockUnlock(lock);
}

void exposure(uint32_t lines, uint32_t gain) { exposureLines = lines; exposureGain = gain; }
}  // namespace

const CameraSource syntheticCamera = {"synthetic picture", describe, start, stop, exposure};
