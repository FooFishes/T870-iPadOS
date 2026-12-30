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
// ---- 收到的声音放在哪里，没有声音的地方怎样变成静音 ----
//
// 时间轴从引擎启动时算起，第 f 帧放在环里 f % 8192 的位置。系统按时钟读，不管这里有没有写，所以断流时必须在它读到之前
// 就把下一圈的位置清零，否则它会再读一遍上一圈的声音。做法：环里只保留 [cleared - 8192, cleared) 这些帧，cleared 总比
// 现在早走 AUDIO_AHEAD 帧，每往前推一段就先清零一段。收到声音时推一次；没有声音时由定时器推（audio_feed_idle），断流多久都一样。
//
// ADSP 和系统计时器用同一个晶振，速度一致，所以声音一段接一段地放，早晚不超过 AUDIO_FEED_SLACK 都算正常。
// 落后更多时分两种情况：
//   只是送晚了，几段会一口气送来：仍放在各自原来的位置，已经离开环的丢掉
//   ADSP 那边断了，后面的声音按正常的间隔到来：从现在重新对准，中间留着静音
// 第一段晚到的分不清是哪一种，按送晚了处理，所以断流恢复时会多静音 10 毫秒，但绝不会把旧声音当成现在的
#define AUDIO_FEED_SLACK 720u       // 15 毫秒。加上一段的长度，要小于系统读取时留的余量（Gts7lAudio.cpp 的 offset）
#define AUDIO_AHEAD 1920u           // 40 毫秒。定时器最多可以晚这么久再加上 offset；越大，留给系统晚读的时间越少
struct audio_feed {
  uint64_t next;                    // 下一段接在哪一帧
  uint64_t cleared, arrived;        // 环里保留到哪一帧；上一段到达的时间
  bool running, behind;             // behind：上一段落后太多
  uint32_t jumps;                   // 重新对准的次数
  uint64_t placed, silent, late, surplus;   // 帧数：放进环里的、断流时补的静音、晚到而丢掉的、比时钟多出来而丢掉的
};
// 引擎启动时调用，整圈清零
void audio_feed_start(struct audio_feed *feed, int16_t *ring);
// now 是现在走到的帧。没有收到声音时也要不断调用，间隔加上误差要小于 AUDIO_AHEAD
void audio_feed_idle(struct audio_feed *feed, int16_t *ring, uint64_t now);
// 收到一段声音。source 的含义同 audio_ring_write
void audio_feed_write(struct audio_feed *feed, int16_t *ring, uint64_t now, const int16_t *source, uint32_t count);

// 绝对值的最大值
uint32_t audio_peak(const int16_t *samples, uint32_t count);

// 一段时间里每个声道的音量，用来在日志里说明两只麦克风各自有没有声音。只留下总数，不留声音
struct audio_level { uint32_t frames, peak[AUDIO_CHANNELS]; int64_t sum[AUDIO_CHANNELS]; uint64_t squares[AUDIO_CHANNELS]; };
void audio_level_add(struct audio_level *level, const int16_t *samples, uint32_t frames);
int32_t audio_level_mean(const struct audio_level *level, uint32_t channel);
// 减去平均值以后的均方根，单位是十分之一，安静时只有几个单位，取整会看不出差别
uint32_t audio_level_rms10(const struct audio_level *level, uint32_t channel);

// 选哪一路交给系统。先用主麦克风；每半秒看一次，正在用的那一路没有声音而另一路有，就换过去。
// 界限随增益而变，现在的 0.5 对应 1 dB。安静的房间里实测：工作的麦克风 0.9 到 2.0，没有供电或停了时钟的 0.0 到 0.1（v167）；
// 没有工作的那一路，开头一秒有启动时的响声，18 dB 时是 0.4 到 2.7（v133、v134），1 dB 时应当是它的七分之一。
// 界限曾经是 1.0，那是 18 dB 时定的，1 dB 时工作着的主麦克风会被当成没有声音（v167）
#define AUDIO_PICK_FRAMES 24000u
#define AUDIO_SILENT_RMS10 5u
struct audio_pick { uint32_t channel; struct audio_level level; };
// 返回 true 表示刚刚换了一路
bool audio_pick_update(struct audio_pick *pick, const int16_t *samples, uint32_t frames);

#ifdef __cplusplus
}
#endif
