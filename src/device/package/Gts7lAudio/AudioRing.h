// 录音缓冲区的计算部分：时间戳、测试音、把收到的数据写进环形缓冲区。不接触硬件，可以在电脑上测试
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_RATE 48000u
#define AUDIO_CHANNELS 2u           // 从 ADSP 收到的：左边是主麦克风，右边是副麦克风
#define AUDIO_RING_FRAMES 8192u     // 一圈的长度，系统要求每走完一圈给出一次时间戳
#define AUDIO_TONE_CYCLES 75u       // 一圈里测试音的周期数，取整数，接头处才连续：75 * 48000 / 8192 = 439.45 Hz

// 音频时钟：第 n 圈开始的时刻是 start + n * 8192 帧。ticks 是系统计时器每秒的次数
struct audio_clock { uint64_t start, ticks; };
uint64_t audio_wrap_time(const struct audio_clock *clock, uint64_t wrap);
// now 时刻已经走完的圈数
uint64_t audio_wraps(const struct audio_clock *clock, uint64_t now);
// now 时刻已经走过的帧数
uint64_t audio_frames(const struct audio_clock *clock, uint64_t now);

// 交给系统的环形缓冲区是单声道。iPad7,1 的内置麦克风由系统自己的处理链加工（j120_top_mic_general），
// 给两个声道时，其中的自动增益报“格式不支持”（-10868），整条线路建不起来，应用看到的采样率是 0
// 用测试音填满一圈。amplitude 是最大值
void audio_fill_tone(int16_t *ring, int16_t amplitude);
// 把一路麦克风的 count 帧写到从 frame 开始的位置，会绕回开头。source 指向收到的双声道里要用的那一路的第一个采样，为空时写静音
void audio_ring_write(int16_t *ring, uint64_t frame, const int16_t *source, uint32_t count);
// 收到的一段数据应当放在哪里。ADSP 和系统计时器用同一个晶振，速度一致，所以平时一段接一段；
// 开始时，或者与现在相差太多时，重新对准：这一段的末尾就是现在
#define AUDIO_FEED_SLACK 720u       // 15 毫秒。加上一段的长度，要小于系统读取时留的余量（Gts7lAudio.cpp 的 offset）
struct audio_feed { uint64_t next; bool running; uint32_t jumps; };
uint64_t audio_feed_place(struct audio_feed *feed, uint64_t now, uint32_t count);

// 绝对值的最大值
uint32_t audio_peak(const int16_t *samples, uint32_t count);

// 一段时间里每个声道的音量，用来在日志里说明两只麦克风各自有没有声音。只留下总数，不留声音
struct audio_level { uint32_t frames, peak[AUDIO_CHANNELS]; int64_t sum[AUDIO_CHANNELS]; uint64_t squares[AUDIO_CHANNELS]; };
void audio_level_add(struct audio_level *level, const int16_t *samples, uint32_t frames);
int32_t audio_level_mean(const struct audio_level *level, uint32_t channel);
// 减去平均值以后的均方根，单位是十分之一，安静时只有几个单位，取整会看不出差别
uint32_t audio_level_rms10(const struct audio_level *level, uint32_t channel);

// 选哪一路交给系统。先用主麦克风；每半秒看一次，正在用的那一路没有声音而另一路有，就换过去。
// v133 和 v134 实测（18 dB，安静的房间）：工作的麦克风有 9 以上的底噪；没有工作的那一路，开头一秒有启动时的响声，
// 均方根 0.4 到 2.7，之后一直是 0。所以第一次录音可能要到约 1 秒才换过去，在那之前交给系统的几乎是静音
#define AUDIO_PICK_FRAMES 24000u
#define AUDIO_SILENT_RMS10 10u
struct audio_pick { uint32_t channel; struct audio_level level; };
// 返回 true 表示刚刚换了一路
bool audio_pick_update(struct audio_pick *pick, const int16_t *samples, uint32_t frames);

#ifdef __cplusplus
}
#endif
