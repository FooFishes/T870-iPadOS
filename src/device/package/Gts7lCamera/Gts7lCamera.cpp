// 相机。启动参数 gts7l-camera=N，数字越大走得越远，0 或不写就是关闭：
//   1  不碰硬件，向系统提供合成的画面（彩条），用来测试插件、系统和应用
#include "CameraService.h"
#include <pexpert/pexpert.h>

extern "C" void gts7l_camera_start(void) {
  unsigned level = 0;
  if (!PE_parse_boot_argn("gts7l-camera", &level, sizeof(level)) || !level) return;
  if (!camera_publish(&syntheticCamera)) LOG("the service could not be published");
}
