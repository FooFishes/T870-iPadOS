// 平板内置麦克风的硬件部分：时钟、寄存器、ADSP 会话。声音按段交给 MicSink。
// 副麦克风的供电（ldoc5）也是 Wi-Fi 天线开关的供电，由 Gts7lPcie 打开，所以要开着 Wi-Fi。
// 主麦克风的供电是 ldoc4（见 TxMacro.h），由这里打开。启动参数 gts7l-mic-supply=0 时只读它的状态，主麦克风没有声音
#pragma once
#include <stdint.h>

// 在 ADSP 驱动的线程里调用，每 10 毫秒一次。samples 指向交错的双声道 16 位采样里要用的那一路（AudioRing.h 的 audio_pick），只在调用期间有效
typedef void (*MicSink)(void *context, const int16_t *samples, uint32_t frames);

// 按启动参数 gts7l-mic 准备硬件，可能需要十几秒，所以要在自己的线程里调用。
// 各级包括前面所有级别；1 到 7 做完检查后恢复原状，返回 false；8 让系统来控制，成功时返回 true
//   1 只读：SMMU 登记表
//   2 启动 ADSP（还需要 gts7l-dsp=6），打开通道，询问它是否就绪
//   3 请 ADSP 给音频寄存器供电、供时钟，然后撤销
//   4 读引脚和时钟寄存器，不写
//   5 设置引脚、麦克风时钟和解调器，读回，再关闭
//   6 启动 ADSP 的音频端口，再停止
//   7 用真正的麦克风录 10 秒，内核自己量音量，每秒记在日志里，第 2 秒之后打开主麦克风的供电作对比，再改变增益、停掉时钟各量一次。
//     不经过 iPadOS，也不是测试音；测试音是另一个参数 gts7l-audio=1（Gts7lAudio.cpp）
//   8 交给 iPadOS
bool mic_prepare(uint32_t level, MicSink sink, void *context);

// 开始或停止录音。立即返回，由单独的线程执行
void mic_listen(bool on);
