// 相机。启动参数 gts7l-camera=N，数字越大走得越远，0 或不写就是关闭：
//   1  不碰硬件，向系统提供合成的画面（彩条），用来测试插件、系统和应用
//   2  另外打印供电、总线、时钟和引脚的现状，只读
//   3  打开相机的供电和时钟，读出每个传感器的识别号，再关掉
//   4  让接收端产生测试数据并写进内存，不用传感器
//   5  每个传感器先输出自带的彩条，再输出真正的画面，打印内容的摘要
//   6  把真正的镜头交给系统，代替合成的画面。不再做上面的检查，硬件只在使用相机时打开
// 录像另有 gts7l-camera-video：1 是 720p30，2 是 1080p30，0 或不写时没有录像用的编码器
// gts7l-camera-log=1 使插件把 CMCapture 的过程也写进日志，只在调试时使用；平时只写错误和每次使用的摘要
// 2 到 5 的检查在开机 gts7l-camera-delay 秒（默认 40）之后进行，避开其他驱动的初始化
#include "CameraService.h"
#include "CameraPower.h"
#include <kern/thread.h>
#include <pexpert/pexpert.h>

namespace {
unsigned level;

void check(void *, wait_result_t) {
  unsigned delay = 40;
  PE_parse_boot_argn("gts7l-camera-delay", &delay, sizeof(delay));
  IOSleep(delay * 1000);
  sensor_camera_check(level);
  LOG("checks finished");
}
}  // namespace

extern "C" void gts7l_camera_start(void) {
  if (!PE_parse_boot_argn("gts7l-camera", &level, sizeof(level)) || !level) return;
  const bool hardware = level > 1 && isThisChip();
  const bool real = level >= 6 && hardware;       // 没有可用的镜头时不会换成合成画面，否则看起来像是相机坏了
  if (level > 1) LOG("level %u, %s, data of %u sensors in this build", level, hardware ? "tablet" : "not this chip, no hardware access", camera_sensor_count);
  if (!camera_publish(real ? &sensorCamera : &syntheticCamera)) LOG("NO camera for iPadOS");
  thread_t thread;
  if (hardware && !real && kernel_thread_start(check, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
