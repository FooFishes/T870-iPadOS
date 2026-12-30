// 内核和相机插件（plugin/）之间的约定。两边一起编译，改动时把 CAMERA_ABI 加一
//
// 内核只交出传感器的原始数据：RAW10，每 5 个字节装 4 个像素（前 4 个字节是高 8 位，第 5 个字节是各自的低 2 位）。
// 变成彩色画面、自动曝光和白平衡都在插件里做：那里可以用浮点和向量指令，出错也不会使系统停止
#pragma once
#include <stdint.h>

enum { CAMERA_ABI = 6, CAMERA_BUFFERS = 4, CAMERA_STREAMS = 3, CAMERA_LOG_BYTES = 480 };

// IOConnectCallMethod 的编号
// CAMERA_START 给出这次采集的编号，之后的调用都带上它：两个镜头共用一个连接，只看是谁打开的，迟到的停止会停掉下一次采集
enum camera_call {
  CAMERA_LOG,        // 入：一行文字；可以另加一个数 1，表示这一行很要紧，行数用完时仍有余地。写进内核日志，因为 mediaserverd 自己的日志在没有调试线时看不到
  CAMERA_INFO,       // 出：struct camera_info
  CAMERA_START,      // 入：第几个镜头。出：编号。前一次还没有停完、画面还没有归还时等它做完；等了 1 秒还没有归还时返回 kIOReturnBusy
  CAMERA_STOP,       // 入：编号。返回时硬件已经停下。编号已经过期时什么也不做。借出去的画面不受影响，仍然要归还
  CAMERA_WAIT,       // 入：编号。出：struct camera_frame。等下一帧，最多 1 秒。返回的缓冲区借给调用者，在归还之前不会被改写；
                     // 再次调用时先归还前一个。
                     // kIOReturnTimeout：暂时没有；其他错误表示不会再有了，例如接收端重启几次都不成功（kIOReturnNotResponding）
  CAMERA_EXPOSURE,   // 入：编号、曝光行数、模拟增益（以 32 为 1 倍）、帧率（每千秒多少帧，15000 到 30000）。曝光更长时帧率会更低
  CAMERA_DONE,       // 入：编号。读完了，归还画面。采集停止之后也有效
};

enum camera_position { CAMERA_BACK = 1, CAMERA_FRONT = 2 };

// 左上角两个像素的颜色。数值的第 0 位表示列的奇偶要对调，第 1 位表示行的奇偶要对调（相对 RGGB）
enum camera_bayer { CAMERA_RGGB, CAMERA_GRBG, CAMERA_GBRG, CAMERA_BGGR };

// 开机时放好、核对过的部分，见 PluginFiles.cpp。缺一项只关掉依赖它的功能
enum camera_part {
  CAMERA_PART_FORMATS = 1,            // 系统目录里是我们的格式表。没有它时系统按原来的表找镜头，什么也找不到
  CAMERA_PART_JPEG = 2,               // 「设置 > 相机 > 格式」是「兼容性最佳」，照片用 JPEG
};

struct camera_stream {
  uint32_t position, sensor;          // sensor：芯片型号，合成画面是 0
  uint32_t width, height;             // 交出的画面
  uint32_t row_bytes, buffer_bytes;   // row_bytes 是最大可能的值，实际的在 camera_frame 里
  uint32_t bayer, black_level;        // black_level 按 10 位计
  uint32_t line_ns;                   // 读出一行的时间
  uint32_t frame_lines;               // 一帧的总行数，包括消隐
  uint32_t exposure_min, exposure_max, gain_max;   // 行数；增益以 32 为 1 倍
  uint32_t focal_um, pixel_nm, f_number_x100;      // 焦距、像素边长、光圈，写进照片信息
};

struct camera_info {
  uint32_t abi, streams;
  uint32_t video;                     // 启动参数 gts7l-camera-video，见 plugin/Encoder.c
  uint32_t log;                       // 启动参数 gts7l-camera-log，见 plugin/Watch.c
  uint32_t parts;                     // enum camera_part
  struct camera_stream stream[CAMERA_STREAMS];
};

struct camera_frame {
  uint64_t host_time;                 // mach_absolute_time，读出开始的时刻
  uint32_t sequence, buffer;          // buffer：第几个缓冲区
  uint32_t exposure, gain;            // 这一帧实际使用的值
  uint32_t dropped;                   // 到现在为止丢了多少帧
  uint32_t row_bytes;                 // 这一帧每行的字节数。硬件是否把行补齐，要收到画面才知道
  uint32_t least_ns, most_ns;         // 传感器拍一帧用多久。写入的值从第几帧起生效没有把握，所以给出最近几帧里最短和最长的，通常相同
};
