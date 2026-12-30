// 麦克风到音频端口之间的硬件设置：引脚、麦克风时钟、把麦克风信号变成 48 kHz 采样的解调器。
// 这里只列出要写的寄存器和顺序，不接触硬件，可以在电脑上测试。
//
// 接线（设备树 bolero-cdc、lpi_pinctrl 和 vendor/etc/mixer_paths.xml）：
//   主麦克风  DMIC1，时钟是音频引脚 6，数据是引脚 7，交给解调器 0。供电是 pm8150a 的 L4（1.8 V）。
//             设备树只让 L4 一直开着，没有写给谁用（三星的 audio_gts7xl_common.dtsi）；v137 实测：关着时没有声音，打开后就有
//   副麦克风  DMIC3，时钟是音频引脚 8，数据是引脚 9，交给解调器 1，供电是 pm8150a 的 L5（1.8 V）
//   两个解调器接到端口 TX_CODEC_DMA_TX_3 的两个声道
// 寄存器的含义取自 Linux 的 lpass-tx-macro.c、lpass-va-macro.c 和 pinctrl-lpass-lpi.c。
// 这些寄存器要在 ADSP 供电并给出时钟以后（MicLink.h 的 MIC_CLOCK_VA_2X）才能访问，否则整机停住
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TX_MACRO_BASE 0x3220000u    // 每个解调器的寄存器从 0x400 开始，间隔 0x80
#define VA_MACRO_BASE 0x3370000u    // 数字麦克风的时钟在这个模块里
#define AUDIO_PINS_BASE 0x33C0000u  // 每个引脚 0x1000
#define AUDIO_PINS 4u               // 用到引脚 6 到 9

// 把 mask 里的位改成 value，再等 wait 毫秒
struct codec_write { uint32_t address, mask, value, wait; };
extern const struct codec_write mic_codec_start[], mic_codec_stop[];
extern const uint32_t mic_codec_start_count, mic_codec_stop_count;

// 解调器的增益，每只麦克风一条，录音时可以随时写。mic_codec_gain 是平时用的 1 dB，也是原厂录音用的值，mic_codec_start 里已经写好。
// 曾经用过 mixer_paths.xml 开头的默认值 18 dB：iPadOS 自己还会放大，安静的环境声约 28 dB，最大值 8000 的测试音约 12 dB（v137、v139），
// 贴近轻声说话就顶到上限（v140），用户也觉得太响。1 dB 时安静的房间里均方根是 1 到 2，最大值 13 到 50，敲边框是 6000。
// mic_codec_test_gain 就是那个 18 dB，只在自检里用（Microphone.cpp 的 rehearse）：底噪应当随它变大，说明数据确实来自解调器
extern const struct codec_write mic_codec_gain[2], mic_codec_test_gain[2];
// 测试用：停止第 n 只麦克风的时钟。真的麦克风随即没有声音，另一只不受影响
extern const struct codec_write mic_codec_silence[2];
// 测试用：解调器 0 改听同一条数据线上的 DMIC0（时钟的另一个边沿），再改回 DMIC1
extern const struct codec_write mic_codec_other_edge, mic_codec_main_edge;
// 引脚的电平寄存器，第 0 位是输入。number 是 6 到 9
#define AUDIO_PIN_LEVEL(number) (AUDIO_PINS_BASE + (number) * 0x1000u + 4u)

// 日志里记录的寄存器。前 mic_codec_early_count 个是引脚和时钟开关，设置之前也可以读；
// 后面的属于解调器，要等模块的时钟打开（mic_codec_start）以后才读。Linux 和原厂驱动也都是先开时钟
struct codec_probe { const char *name; uint32_t address; };
extern const struct codec_probe mic_codec_probes[];
extern const uint32_t mic_codec_probe_count, mic_codec_early_count;

#ifdef __cplusplus
}
#endif
