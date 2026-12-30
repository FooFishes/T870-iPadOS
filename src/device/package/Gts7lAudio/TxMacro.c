#include "TxMacro.h"

#define PIN(number, offset) (AUDIO_PINS_BASE + (number) * 0x1000u + (offset))
#define VA(offset) (VA_MACRO_BASE + (offset))
#define TX(offset) (TX_MACRO_BASE + (offset))
#define DECODER(n, offset) (TX_MACRO_BASE + 0x400u + (n) * 0x80u + (offset))
#define COUNT(list) (sizeof(list) / sizeof((list)[0]))

// 引脚设置：第 0、1 位上下拉，第 2 到 5 位功能，第 6 到 8 位驱动强度（0 是 2 mA），第 9 位输出
enum { PIN_SETUP = 0x3FF, PIN_MICROPHONE = 1 << 2, PIN_OUTPUT = 1 << 9, PIN_HIGH = 2 };
// 解调器：路径控制的低 4 位是采样率（4 是 48 kHz），第 4 位静音，第 5 位时钟；
// 路径设置的第 7 位选数字麦克风，第 5、6 位是高通滤波（1 是 75 Hz，2 是 150 Hz）
enum { PATH_CONTROL = 0x00, PATH_SETUP = 0x04, VOLUME = 0x0C, FILTER_GATE = 0x18 };
enum { RATE_48K = 4, MUTE = 1 << 4, CLOCK = 1 << 5, FROM_DIGITAL = 1 << 7, HIGH_PASS = 3 << 5, HIGH_PASS_75 = 1 << 5, HIGH_PASS_150 = 2 << 5 };
// 麦克风的时钟：第 0 位开关，第 1 到 3 位分频（2 是除以 4，9.6 MHz / 4 = 2.4 MHz，与设备树的 tx-dmic-sample-rate 相同）
// 18 dB 时贴近轻声说话就会顶到上限（v140），系统自己还会再放大约 12 dB，所以用原厂的值
enum { STOCK_GAIN = 1, GAIN = STOCK_GAIN };   // dB，寄存器是有符号的 8 位，-84 到 40
enum { MIC_CLOCK_ON = 1, MIC_CLOCK_DIVIDE = 7 << 1, MIC_CLOCK_BY_4 = 2 << 1 };

// 声音刚开始时先用较高的滤波频率，直流分量消失得快，稳定后再降到 75 Hz
#define DECODER_ON(n, microphone) \
  {TX(0x104 + 8 * (n)), 0x01, 0, 0}, {TX(0x100 + 8 * (n)), 0xF0, ((microphone) + 1) << 4, 0}, \
  {DECODER(n, PATH_SETUP), FROM_DIGITAL | 6, FROM_DIGITAL, 0}, {DECODER(n, PATH_CONTROL), 0xF | MUTE, RATE_48K | MUTE, 0}, \
  {DECODER(n, PATH_CONTROL), CLOCK, CLOCK, 0}, {DECODER(n, FILTER_GATE), 1, 0, 1}, \
  {DECODER(n, PATH_SETUP), HIGH_PASS, HIGH_PASS_150, 0}, {DECODER(n, FILTER_GATE), 3, 2, 0}, {DECODER(n, FILTER_GATE), 3, 0, 0}, \
  {DECODER(n, FILTER_GATE), 3, 1, 6}, {DECODER(n, VOLUME), 0xFF, GAIN, 0}
#define FILTER_SETTLED(n) \
  {DECODER(n, PATH_SETUP), HIGH_PASS, HIGH_PASS_75, 0}, {DECODER(n, FILTER_GATE), 2, 2, 1}, {DECODER(n, FILTER_GATE), 2, 0, 0}
#define DECODER_OFF(n) {DECODER(n, PATH_CONTROL), MUTE, MUTE, 0}, {DECODER(n, PATH_CONTROL), CLOCK, 0, 0}

const struct codec_write mic_codec_start[] = {
  // VA 模块的主时钟和帧计数器，计数器先清零
  {VA(0x00), 1, 1, 0}, {VA(0x04), 3, 3, 0}, {VA(0x04), 3, 1, 0}, {VA(0x80), 2, 2, 0},
  // TX 模块：主时钟 9.6 MHz
  {TX(0x90), 1, 1, 0}, {TX(0x00), 1, 1, 0}, {TX(0x04), 1, 1, 0},
  // 引脚：时钟先设电平再打开输出
  {PIN(6, 4), PIN_HIGH, PIN_HIGH, 0}, {PIN(6, 0), PIN_SETUP, PIN_MICROPHONE | PIN_OUTPUT, 0}, {PIN(7, 0), PIN_SETUP, PIN_MICROPHONE, 0},
  {PIN(8, 4), PIN_HIGH, PIN_HIGH, 0}, {PIN(8, 0), PIN_SETUP, PIN_MICROPHONE | PIN_OUTPUT, 0}, {PIN(9, 0), PIN_SETUP, PIN_MICROPHONE, 0},
  // 麦克风的时钟：0 号给 DMIC0 和 1，1 号给 DMIC2 和 3
  {VA(0x94), 0x80, 0, 0},
  {VA(0x84), MIC_CLOCK_DIVIDE, MIC_CLOCK_BY_4, 0}, {VA(0x84), MIC_CLOCK_ON, MIC_CLOCK_ON, 0},
  {VA(0x88), MIC_CLOCK_DIVIDE, MIC_CLOCK_BY_4, 0}, {VA(0x88), MIC_CLOCK_ON, MIC_CLOCK_ON, 0},
  DECODER_ON(0, 1),
  DECODER_ON(1, 3),
  // 麦克风给出时钟后需要一点时间才稳定，之后取消静音
  {DECODER(0, PATH_CONTROL), 0, 0, 40},
  {DECODER(0, PATH_CONTROL), MUTE, 0, 0}, {DECODER(1, PATH_CONTROL), MUTE, 0, 260},
  FILTER_SETTLED(0),
  FILTER_SETTLED(1),
};
const uint32_t mic_codec_start_count = COUNT(mic_codec_start);

const struct codec_write mic_codec_stop[] = {
  DECODER_OFF(0),
  DECODER_OFF(1),
  {VA(0x84), MIC_CLOCK_ON, 0, 0}, {VA(0x88), MIC_CLOCK_ON, 0, 0},
  {PIN(6, 0), PIN_OUTPUT, 0, 0}, {PIN(8, 0), PIN_OUTPUT, 0, 0},
  {TX(0x04), 1, 0, 0}, {TX(0x00), 1, 0, 0},
  {VA(0x04), 1, 0, 0}, {VA(0x00), 1, 0, 0},
};
const uint32_t mic_codec_stop_count = COUNT(mic_codec_stop);

const struct codec_write mic_codec_stock_gain[2] = {{DECODER(0, VOLUME), 0xFF, STOCK_GAIN, 0}, {DECODER(1, VOLUME), 0xFF, STOCK_GAIN, 0}};
const struct codec_write mic_codec_gain[2] = {{DECODER(0, VOLUME), 0xFF, GAIN, 0}, {DECODER(1, VOLUME), 0xFF, GAIN, 0}};
const struct codec_write mic_codec_silence[2] = {{VA(0x84), MIC_CLOCK_ON, 0, 0}, {VA(0x88), MIC_CLOCK_ON, 0, 0}};

const struct codec_write mic_codec_other_edge = {TX(0x100), 0xF0, 1 << 4, 0}, mic_codec_main_edge = {TX(0x100), 0xF0, 2 << 4, 0};

const struct codec_probe mic_codec_probes[] = {
  {"pin6", PIN(6, 0)}, {"pin7", PIN(7, 0)}, {"pin8", PIN(8, 0)}, {"pin9", PIN(9, 0)},
  {"va clock", VA(0x00)}, {"va counter", VA(0x04)}, {"va top", VA(0x80)}, {"mic clock 0", VA(0x84)}, {"mic clock 1", VA(0x88)}, {"mic reset", VA(0x94)},
  {"tx clock", TX(0x00)}, {"tx counter", TX(0x04)}, {"tx rate", TX(0x90)},
  {"input 0", TX(0x100)}, {"input 1", TX(0x108)},
  {"path 0", DECODER(0, PATH_CONTROL)}, {"setup 0", DECODER(0, PATH_SETUP)}, {"volume 0", DECODER(0, VOLUME)},
  {"path 1", DECODER(1, PATH_CONTROL)}, {"setup 1", DECODER(1, PATH_SETUP)}, {"volume 1", DECODER(1, VOLUME)},
};
const uint32_t mic_codec_probe_count = COUNT(mic_codec_probes), mic_codec_early_count = 13;
