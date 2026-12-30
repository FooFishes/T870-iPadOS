// 本机的两个协处理器：音频（ADSP）和传感器（SLPI）。给麦克风、传感器等驱动用的接口
#pragma once
#include <stddef.h>
#include <stdint.h>

enum class Processor { audio, sensors };

// 加载、认证、启动。它报告“就绪”或者超时才返回，最多约 15 秒，所以要在自己的线程里调用。
// 可以多次调用，几个线程同时启动同一颗时后到的等先到的做完；已经在运行时立即返回 true。两颗互不等待，
// 只在共用的公共内存、供电和装载固件这几步排队。没能启动时不会再试，以后都返回 false。
// 启动参数 gts7l-dsp 限制能走到哪一步，不够时返回 false，见 Gts7lDsp.cpp
bool dsp_start(Processor);

// 收到一条完整的消息。每条通道有自己的线程，按到达的顺序一条一条调用，不在中断里，也不持有锁；可以在里面调用 dsp_send。
// 慢了只耽误这条通道自己。data 只在调用期间有效
typedef void (*DspReceive)(void *context, const void *data, size_t size);

// 处理器里提供服务的进程（ADSP 的音频进程、SLPI 的传感器进程）比处理器本身晚就绪，在那以前发给它的消息会被丢掉或者拒绝。
// 等到它就绪或者时间到，返回它是否就绪。要先用 dsp_start 启动
bool dsp_wait_process(Processor, unsigned milliseconds);

struct DspChannel;

// 按名称打开一条 GLINK 通道，例如 "apr_audio_svc"、"IPCRTR"。对方也打开之后才返回，最多等 5 秒，失败返回 nullptr。
// 名称不能重复打开。通道一直有效，没有关闭
DspChannel *dsp_open(Processor, const char *name, DspReceive, void *context);

// 发送一条消息。对方暂时没有地方放时会等，最多 1 秒。不能在中断里调用
bool dsp_send(DspChannel *, const void *data, size_t size);
