// 合成的画面。没有传感器也能测试插件、系统和应用；模拟器里只有它。
// 后置是干净的，前置加上暗处那样的噪点：噪点几乎不能压缩，录像的编码速度和码率要用它来量，而不必录下真实的画面
#include "CameraService.h"
#include "Pattern.h"
#include <kern/clock.h>
#include <kern/thread.h>

namespace {
constexpr uint32_t width = 960, height = 720;
camera_stream shape;
IOBufferMemoryDescriptor *const *memory;
IOLock *lock;
bool running, finished = true, noisy;
pattern_noise *noise;            // 第一次用前置时申请，一直留着
uint32_t exposureLines = 1000, exposureGain = 32, frameRate = 30000;       // frameRate：每千秒多少帧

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
  uint64_t spent = 0, most = 0, next = mach_absolute_time();
  IOLockLock(lock);
  while (running) {
    const uint32_t lines = exposureLines, gain = exposureGain;
    uint64_t period;
    const uint32_t every = static_cast<uint32_t>(1000 * NSEC_PER_SEC / frameRate);
    nanoseconds_to_absolutetime(every, &period);
    IOLockUnlock(lock);
    next = max(next + period, mach_absolute_time());                       // 按时刻表走，醒得晚一点不会使后面的都推迟
    const int buffer = camera_next_buffer(-1);
    if (buffer >= 0) {
      const uint64_t now = mach_absolute_time();
      uint8_t *picture = static_cast<uint8_t *>(memory[buffer]->getBytesNoCopy());
      // 200 行、1 倍增益时是标准亮度，自动曝光应当停在附近
      pattern_draw(&format, tick, min(static_cast<uint64_t>(lines) * gain * 256 / (200 * 32), 4096), picture);
      if (noisy) noise_add(noise, &format, tick, picture);
      tick++;
      const uint64_t took = mach_absolute_time() - now;
      spent += took;
      most = max(most, took);
      camera_frame_done(static_cast<uint32_t>(buffer), now, lines, gain, shape.row_bytes, every, every);
    }
    IOLockLock(lock);
    if (running) IOLockSleepDeadline(lock, &running, next, THREAD_UNINT);
  }
  uint64_t average = 0, longest = 0;
  absolutetime_to_nanoseconds(tick ? spent / tick : 0, &average);
  absolutetime_to_nanoseconds(most, &longest);
  LOG("synthetic picture %s noise: %u frames, %llu us to draw one, %llu us at most", noisy ? "with" : "without", tick, average / 1000, longest / 1000);
  finished = true;
  IOLockWakeup(lock, &finished, false);
  IOLockUnlock(lock);
}

IOReturn start(uint32_t stream, IOBufferMemoryDescriptor *const buffers[CAMERA_BUFFERS]) {
  if (!lock && !(lock = IOLockAlloc())) return kIOReturnNoMemory;
  noisy = stream == 1;
  if (noisy && !noise) {
    if (!(noise = static_cast<pattern_noise *>(IOMallocData(sizeof(*noise))))) return kIOReturnNoMemory;
    noise_setup(noise, shape.black_level, NOISE_READ, NOISE_LIGHT, 870);
  }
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

// 只在采集期间调用，那时锁已经有了
void exposure(uint32_t lines, uint32_t gain, uint32_t rate) {
  IOLockLock(lock);
  exposureLines = lines;
  exposureGain = gain;
  frameRate = rate;
  IOLockUnlock(lock);
}
}  // namespace

const CameraSource syntheticCamera = {"synthetic picture", describe, start, stop, exposure};
