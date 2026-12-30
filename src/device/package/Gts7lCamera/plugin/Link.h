// 与内核里的相机服务通信。服务的类名是 AppleH13CamIn：CMCapture 按这个名字找到服务后才会加载本插件
#pragma once
#include "Apple.h"
#include "../CameraAbi.h"

bool link_open(void);                          // 只做一次，之后直接返回结果
const struct camera_info *link_info(void);
// 写进内核日志。相同的行只在第 1、2、4、8…… 次写，后面注明次数：应用不停重试时，否则几秒就会用完内核允许的行数。返回这次是否写了
bool link_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
int link_start(uint32_t stream);
void link_stop(void);
int link_wait(struct camera_frame *frame);
void link_exposure(uint32_t lines, uint32_t gain);
const uint8_t *link_buffer(uint32_t index);
