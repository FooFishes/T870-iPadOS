// 平板自己的镜头。每个镜头的数据在 Sensor.h 的表里，由 sensors.py 从厂商文件生成
#include "Cci.h"
#include "Receiver.h"
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t, void *, integer_t priority, thread_t *);

namespace {
constexpr uint8_t untouched = 0xee;                    // 开始前写进缓冲区的内容，用来看出硬件写了哪些地方
IOLock *lock;                                          // 保护下面几项
bool running, finished = true;
struct Setting { uint32_t lines, gain, rate; } wanted; // 使用者要的。三个值属于同一次设置，要在锁里一起写、一起取。rate：每千秒多少帧
const sensor *active;
struct Written { uint32_t lines, gain, frame; } initial; // 启动时写进传感器的，接收画面的线程从它开始。frame：一帧的总行数
ReceiverInput input;
uint32_t rowBytes, bufferBytes;
enum Stage : uint8_t { powered = 1, onBus = 2, supplied = 4, receiving = 8, streaming = 16 };
uint8_t stages;                                        // begin 走过了哪几步，end 只撤销这些
unsigned frameMs;                                      // 停止时最多等多久，见 receiver_stop
IOBufferMemoryDescriptor *const *memory;

uint32_t padded(uint32_t width) { return (width / 4 * 5 + 15) & ~15u; }
uint8_t *bytes(int buffer) { return static_cast<uint8_t *>(memory[buffer]->getBytesNoCopy()); }
// 相机不经过处理器的缓存：读之前把缓存里的旧内容丢掉
void refresh(int buffer) { memory[buffer]->performOperation(kIOMemoryIncoherentIOFlush, 0, memory[buffer]->getLength()); }

const sensor *atPosition(uint32_t position) {
  for (unsigned i = 0; i < camera_sensor_count; i++) if (camera_sensors[i].position == position) return &camera_sensors[i];
  return nullptr;
}

bool identify(const sensor &s) {
  uint16_t id = 0;
  if (!sensor_read(s, SENSOR_ID, 2, &id)) return false;
  LOG("%s: id %04x, %s", s.name, id, id == s.id ? "as expected" : "NOT the expected one");
  return id == s.id;
}

// 几个值要在同一帧生效，所以放在一组里。中间出错也要结束这一组，否则传感器不再接受新的值
// 帧率由一帧的总行数决定。曝光比一帧还长时，总行数跟着增加，帧率随之降低
uint32_t frameLines(const sensor &s, uint32_t lines, uint32_t rate) { return max(frame_lines_for(s.frame_lines_30, rate), lines + s.margin); }
bool setExposure(const sensor &s, uint32_t lines, uint32_t gain, uint32_t frame) {
  const bool written = sensor_write_register(s, SENSOR_HOLD, 1, 1) && sensor_write_register(s, SENSOR_FRAME_LINES, static_cast<uint16_t>(frame), 2) &&
                       sensor_write_register(s, SENSOR_EXPOSURE, static_cast<uint16_t>(lines), 2) &&
                       sensor_write_register(s, SENSOR_GAIN, static_cast<uint16_t>(gain), 2);
  return sensor_write_register(s, SENSOR_HOLD, 0, 1) && written;
}

Setting usual(const sensor &s) { return {s.frame_lines_30 / 4u, 64, 30000}; }          // 使用者还没有要求时
bool configure(const sensor &s, unsigned pattern) {
  const Setting first = usual(s);
  initial = {first.lines, first.gain, frameLines(s, first.lines, first.rate)};
  return sensor_write_table(s, s.setup, s.setup_count) && sensor_write_table(s, s.mode, s.mode_count) &&
         sensor_write_register(s, SENSOR_TEST_PATTERN, static_cast<uint16_t>(pattern), 2) &&
         setExposure(s, initial.lines, initial.gain, initial.frame);
}

void clearBuffers() {
  for (int i = 0; i < CAMERA_BUFFERS; i++) { memset(bytes(i), untouched, memory[i]->getLength()); refresh(i); }
}

// 从断电到画面开始。s 为空时用 CSID 自带的测试数据。每一步都先登记再做，因为做到一半失败也要撤销
bool begin(const sensor *s, uint32_t width, uint32_t height, unsigned pattern) {
  if (!power_open()) return false;                       // 失败时它自己撤销
  stages = powered | onBus;
  if (!cci_open()) return false;
  if (!power_memory_ready()) { LOG("no path to memory, not receiving"); return false; }
  input = {width, height, s ? s->phy : 0u, s ? s->lanes : 4u, s ? s->settle : 0u, !s};
  // 上次可能没有停下，还在写缓冲区。确认停下之前，不能改它用的映射，也不能清空缓冲区。复位要先有供电和时钟，所以排在这里
  if (!receiver_rest(input.phy)) return false;
  if (!receiver_memory(memory, CAMERA_BUFFERS)) { LOG("no memory the camera can reach"); return false; }
  clearBuffers();
  rowBytes = 0;
  frameMs = 40;
  if (s) {
    stages |= supplied;
    if (!sensor_supply(*s, true) || !identify(*s) || !configure(*s, pattern)) return false;
  }
  stages |= receiving;
  if (!receiver_start(input, 0, 1)) return false;
  if (!s) return true;
  stages |= streaming;
  return sensor_write_table(*s, s->start, s->start_count);
}
// 可以重复调用：放弃之后已经断过电，使用者来停止时不再做一遍
void end(const sensor *s) {
  if (stages & streaming) sensor_write_table(*s, s->stop, s->stop_count);
  if ((stages & receiving) && !receiver_stop(input, frameMs)) LOG("the receiver does NOT confirm that it stopped");
  if (stages & supplied) sensor_supply(*s, false);
  if (stages & onBus) cci_close();
  if ((stages & powered) && power_close()) receiver_unpowered();
  stages = 0;
}

// ---- 交给系统使用 ----

void describe(camera_info *info) {
  info->streams = 0;
  constexpr uint32_t positions[] = {CAMERA_BACK, CAMERA_FRONT};
  for (uint32_t position : positions) {
    const sensor *s = atPosition(position);
    if (!s) continue;
    bufferBytes = max(bufferBytes, padded(s->width) * s->height);
    const bool front = position == CAMERA_FRONT;
    // 黑电平 64 是三星传感器的通常数值；焦距和光圈只写进照片信息，是估计值
    info->stream[info->streams++] = {position, s->id, s->width, s->height, padded(s->width), 0, s->bayer, 64, s->line_ns, s->frame_lines_30, 4,
                                     static_cast<uint32_t>(s->frame_lines_30 - s->margin), s->gain_max, front ? 2400u : 1800u, 1120, front ? 200u : 220u};
  }
  for (uint32_t i = 0; i < info->streams; i++) info->stream[i].buffer_bytes = bufferBytes;
}

// 让接收端重新开始，缓冲区也重新排队。复位没有得到确认时，硬件可能还在写旧的地址，不能重新开始
enum Restart { restarted, notStarted, notStopped };
Restart restart(const sensor &s, frame_queue *queue) {
  sensor_write_table(s, s.stop, s.stop_count);
  if (!receiver_stop(input, frameMs)) return notStopped;
  const int first = camera_next_buffer(-1), other = camera_next_buffer(first);
  *queue = {static_cast<int8_t>(first), static_cast<int8_t>(other)};
  return receiver_start(input, first, other) && sensor_write_table(s, s.start, s.start_count) ? restarted : notStarted;
}

uint64_t nanoseconds() {
  uint64_t now;
  absolutetime_to_nanoseconds(mach_absolute_time(), &now);
  return now;
}

void receive(void *, wait_result_t) {
  const sensor &s = *active;
  frame_queue queue = {0, 1};
  // 传感器里现在的，不是使用者要的：本线程轮到之前可能已经有了新的设置，当成写过的话就丢了
  Written written = initial, history[3] = {written, written, written};     // 写入的曝光要两帧之后才出现在画面里
  uint32_t count = 0, restarts = 0;
  uint64_t readoutTicks;
  nanoseconds_to_absolutetime(static_cast<uint64_t>(s.line_ns) * s.height, &readoutTicks);
  recovery state = {};
  recovery_started(&state, nanoseconds(), true);
  bool over = false;                                                       // 放弃了，只等使用者来停止
  IOLockLock(lock);
  while (running) {
    uint64_t wake;
    clock_interval_to_deadline(over ? 100 : 1, kMillisecondScale, &wake);
    IOLockSleepDeadline(lock, &running, wake, THREAD_UNINT);
    if (!running) break;
    if (over) continue;
    const Setting asked = wanted;
    IOLockUnlock(lock);
    const uint32_t lines = exposure_limit(asked.lines, min(2u * s.frame_lines_30, 0xffffu), s.margin), gain = max(32u, min(asked.gain, static_cast<uint32_t>(s.gain_max)));
    const Written next = {lines, gain, frameLines(s, lines, asked.rate)};
    const uint64_t now = mach_absolute_time(), nowNs = nanoseconds();
    uint32_t longest = written.frame, shortest = written.frame;            // 刚写入的值何时生效不确定，等待时按最近几帧里最长的算
    for (const auto &h : history) { longest = max(longest, h.frame); shortest = min(shortest, h.frame); }
    const uint64_t period = static_cast<uint64_t>(s.line_ns) * longest, waited = nowNs - state.last;
    frameMs = static_cast<unsigned>(period / NSEC_PER_MSEC) + 8;
    const bool done = receiver_frame_done();
    const recovery_step step = recovery_look(&state, nowNs, done, period);
    if (step == RECOVERY_DELIVER || step == RECOVERY_SKIP) {
      const int buffer = frame_done(&queue);
      if (buffer >= 0 && step == RECOVERY_DELIVER) {
        refresh(buffer);
        if (!rowBytes) {
          rowBytes = received_row(bytes(buffer), s.width, s.height, untouched);
          LOG("%s: rows of %u bytes", s.name, rowBytes);
        }
        camera_frame_done(static_cast<uint32_t>(buffer), now - readoutTicks, history[0].lines, history[0].gain, rowBytes, s.line_ns * shortest, s.line_ns * longest);
      }
      queue.next = static_cast<int8_t>(camera_next_buffer(queue.writing));
      receiver_queue(queue.next);
      history[0] = history[1];
      history[1] = history[2];
      if ((next.lines != written.lines || next.gain != written.gain || next.frame != written.frame) && setExposure(s, next.lines, next.gain, next.frame)) written = next;
      history[2] = written;
      if (++count == 30) receiver_log("30 frames");
    } else if (step != RECOVERY_WAIT) {
      LOG("%s after %llu ms, period %llu ms, %u frames, restart %u", done ? "a frame came late" : "no frame", waited / NSEC_PER_MSEC, period / NSEC_PER_MSEC, count, state.tries);
      receiver_log("lost");
      const Restart result = step == RECOVERY_GIVE_UP ? notStarted : restart(s, &queue);
      over = step == RECOVERY_GIVE_UP || result == notStopped;
      if (over) {
        LOG("%s: giving up, %s", s.name, result == notStopped ? "the receiver does NOT stop" : "too many restarts");
        end(&s);                                                           // 使用者来停止之前不必一直通电
        camera_source_failed();
      } else {
        restarts++;
        if (result == notStarted) LOG("the receiver does NOT restart");
        for (auto &h : history) h = written;
        recovery_started(&state, nanoseconds(), result == restarted);
      }
    }
    IOLockLock(lock);
  }
  LOG("%s: %u frames received, %u restarts%s", s.name, count, restarts, over ? ", gave up" : "");
  finished = true;
  IOLockWakeup(lock, &finished, false);
  IOLockUnlock(lock);
}

void exposure(uint32_t lines, uint32_t gain, uint32_t rate) {
  if (!lock) return;
  IOLockLock(lock);
  wanted = {lines, gain, rate};
  IOLockUnlock(lock);
}

IOReturn start(uint32_t stream, IOBufferMemoryDescriptor *const buffers[CAMERA_BUFFERS]) {
  memory = buffers;
  camera_info info = {};
  describe(&info);
  active = atPosition(info.stream[stream].position);
  if (!lock && !(lock = IOLockAlloc())) return kIOReturnNoMemory;
  unsigned pattern = 0;
  PE_parse_boot_argn("gts7l-camera-pattern", &pattern, sizeof(pattern));   // 1 到 4：传感器自带的测试图
  const Setting first = usual(*active);
  exposure(first.lines, first.gain, first.rate);                           // 不沿用上一次采集的
  if (!begin(active, active->width, active->height, pattern)) { end(active); return kIOReturnIOError; }
  running = true;
  finished = false;
  thread_t thread;
  constexpr integer_t priority = 92;                                       // 每帧只有 33 毫秒，不能被普通线程挡住
  if (kernel_thread_start_priority(receive, nullptr, priority, &thread) != KERN_SUCCESS) { running = false; finished = true; end(active); return kIOReturnNoResources; }
  thread_deallocate(thread);
  return kIOReturnSuccess;
}

void stop() {
  IOLockLock(lock);
  running = false;
  IOLockWakeup(lock, &running, false);
  while (!finished) IOLockSleep(lock, &finished, THREAD_UNINT);
  IOLockUnlock(lock);
  end(active);
}

// ---- 逐级检查 ----

// 收几帧，打印内容的摘要。count 帧之后停止。
// 真实的画面只留在内存里：日志里只有统计数字，没有像素，看完就清掉，也不写进任何文件
void tryReceive(const char *name, const sensor *s, uint32_t width, uint32_t height, unsigned pattern, unsigned count) {
  const bool started = begin(s, width, height, pattern);
  unsigned frames = 0;
  uint64_t first = 0, last = 0;
  if (started) {
    frame_queue queue = {0, 1};
    for (unsigned ms = 0; ms < 2000 && frames < count; ms++) {
      IOSleep(1);
      if (!receiver_frame_done()) continue;
      last = mach_absolute_time();
      if (!frames++) first = last;
      const int buffer = frame_done(&queue);
      queue.next = static_cast<int8_t>(buffer);
      receiver_queue(buffer);
    }
    receiver_log(name);
  }
  uint64_t elapsed = 0;
  absolutetime_to_nanoseconds(last - first, &elapsed);
  LOG("%s: %s, %u frames, %llu us each", name, started ? "started" : "did NOT start", frames, frames > 1 ? elapsed / 1000 / (frames - 1) : 0);
  end(s);
  if (!frames) { if (s) clearBuffers(); return; }
  refresh(0);
  const uint8_t *data = bytes(0);
  uint32_t used = bufferBytes;
  while (used && data[used - 1] == untouched) used--;
  const uint32_t row = received_row(data, width, height, untouched);
  const raw_summary r = raw_look(data, width, height, row);
  LOG("%s: %u bytes written, expected %u or %u, row %u, means %u %u %u %u, %u to %u, detail %u", name, used, width / 4 * 5 * height, padded(width) * height, row, r.mean[0], r.mean[1],
      r.mean[2], r.mean[3], r.low, r.high, r.detail);
  if (s && !pattern) return clearBuffers();
  const uint32_t shown[] = {0, 1, height / 2};
  for (uint32_t line : shown) {
    const uint8_t *p = data + line * row;
    LOG("%s: line %u: %02x%02x%02x%02x%02x %02x%02x%02x%02x%02x %02x%02x%02x%02x%02x %02x%02x%02x%02x%02x", name, line, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8],
        p[9], p[10], p[11], p[12], p[13], p[14], p[15], p[16], p[17], p[18], p[19]);
  }
}
}  // namespace

const CameraSource sensorCamera = {"tablet cameras", describe, start, stop, exposure};

void sensor_camera_check(unsigned level) {
  static IOBufferMemoryDescriptor *own[CAMERA_BUFFERS];                   // 合成画面同时可能在用系统的那一组
  camera_info info = {};
  bufferBytes = padded(1296) * 972;                                       // 没有传感器资料时，测试数据也放得下
  describe(&info);
  LOG("level %u: state before any change", level);
  power_look();
  if (level < 3) return;
  LOG("level 3: power, clocks and sensor identities");
  if (power_open() && cci_open())
    for (unsigned i = 0; i < camera_sensor_count; i++) {
      const sensor &s = camera_sensors[i];
      if (sensor_supply(s, true)) identify(s);
      sensor_supply(s, false);
    }
  cci_close();
  power_close();
  if (level < 4) return;
  LOG("level 4: test data of the CSID to memory");
  if (!camera_allocate(own, bufferBytes)) return LOG("not enough memory");
  memory = own;
  tryReceive("generator", nullptr, 1296, 972, 0, 5);
  if (level < 5) return;
  for (unsigned i = 0; i < camera_sensor_count; i++) {
    const sensor &s = camera_sensors[i];
    LOG("level 5: %s, colour bars, then the real picture", s.name);
    tryReceive("bars", &s, s.width, s.height, 2, 5);
    tryReceive("picture", &s, s.width, s.height, 0, 10);
  }
}
