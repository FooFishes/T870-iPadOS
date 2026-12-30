// 与内核里的相机服务通信。服务的类名是 AppleH13CamIn：CMCapture 按这个名字找到服务后才会加载本插件
#pragma once
#include "Apple.h"
#include "../CameraAbi.h"

bool link_open(void);                          // 成功之后直接返回。服务还没有准备好时返回假，下次再试
const struct camera_info *link_info(void);     // 连上时的内容。parts 之后还会变，用下面的
// 内核对各个文件的检查结果，enum camera_part。连上得早的话，记住的是检查之前的结果；again 为真时再问一次内核
uint32_t link_parts(bool again);
// 写进内核日志。相同的行只在第 1、2、4、8…… 次写，后面注明次数：应用不停重试时，否则几秒就会用完内核允许的行数。返回这次是否写了
bool link_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
// 同上，但内核日志快满时仍然写得进去。只用于失败的原因和每次使用的结论
bool link_error(const char *format, ...) __attribute__((format(printf, 1, 2)));
// number 是这次采集的编号，见 CameraAbi.h。带着过期的编号来停止，什么也不会发生
int link_start(uint32_t stream, uint32_t *number);
void link_stop(uint32_t number);
enum { LINK_NOTHING_YET = (int)0xe00002d6 };   // kIOReturnTimeout。其他错误都表示不会再有画面
int link_wait(uint32_t number, struct camera_frame *frame);
void link_done(uint32_t number);               // 读完了这一帧。采集停止之后也要归还，否则下一次采集不能开始
void link_exposure(uint32_t number, uint32_t lines, uint32_t gain, uint32_t rate);
const uint8_t *link_buffer(uint32_t index);
