// 双系统选择程序各部分共用的定义。运行时 MMU 和缓存都关闭，内存按设备内存访问，所以不能有不对齐的读写。
// SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum choice { CHOICE_NONE = 0, CHOICE_ANDROID = 1, CHOICE_IPADOS = 2, CHOICE_RECOVERY = 3 };

// 镜像的内容和设置，由 build.py 写在选择程序的第 8 字节。偏移都从安卓内核的开头算起
struct image {
  char magic[8];              // "GTS7DUAL"
  uint32_t version;           // 1
  uint32_t stage;             // 选择程序的偏移
  uint32_t original, patched; // 安卓内核的第一条指令：原来的，和换上去的跳转
  uint32_t android_size;      // 安卓内核文件的长度
  uint32_t firmware, firmware_size; // BootShim 和 UEFI
  uint32_t payload, payload_size;   // iPadOS 内核等，原来放在 boot 镜像的 ramdisk 里
  uint32_t choice;            // 默认启动哪个系统
  uint32_t timeout;           // 菜单等待的毫秒数
  uint32_t remember;          // 0 不访问闪存，1 读取上次的选择，2 另外保存新的选择
  uint32_t test;              // 1 表示 QEMU 测试版，编译时写入
  uint32_t android_room;      // 安卓内核头部里原来的大小（含 .bss）。合成的内核更大时，build.py 改过那个字段
};
_Static_assert(sizeof(struct image) == 64, "build.py 按这个布局填写");
#ifdef HOST_TEST
extern const struct image *test_image;   // 测试把它放在模拟的内核后面
#define gImage (*test_image)
#else
extern const struct image gImage;
#endif

// Log.c：写进 ramoops 的转储区，重启后在 TWRP 或安卓里是 /sys/fs/pstore/dmesg-ramoops-0
void log_start(void);
void log_print(const char *format, ...) __attribute__((format(printf, 1, 2)));
#define LOG(format, ...) log_print(format "\n", ##__VA_ARGS__)

// Hardware.c
uint32_t milliseconds(void);
void delay_us(uint32_t us);
void watchdog_pet(void);
// 写回并作废缓存。直接写内存之前要先做一次，否则缓存里的旧内容以后会盖掉新的
void clean_range(const void *start, size_t length);
void cpu_state(uint64_t *control, uint64_t *level);

// Copy.c：两边都要 16 字节对齐。长度不是 16 的倍数时，末尾逐字节复制，不会多写
void copy_exact(uint64_t to, uint64_t from, uint64_t length);

// Keys.c：BUTTON_* 见 Menu.h。读不到时返回 false
bool keys_start(void);
bool keys_read(uint8_t *pressed);

// Screen.c
void screen_clear(void);
void screen_line(unsigned row, const char *text, bool selected);

// Storage.c：上次的选择，存在 ipados-hashes 分区末尾没有使用的一块里
enum choice storage_load(void);
bool storage_save(enum choice choice);
// 控制器没有答复，已经被停掉。安卓会重新初始化它；iPadOS 依靠引导器留下的链路，这次不能启动
bool storage_stopped(void);
// 发出的请求没有确认做完，控制器也没有确认停下。它可能还会写选择程序用过的内存，应当先复位整个芯片
bool storage_unconfirmed(void);
// 重启没有生效、又要把内存交给安卓时用：再停用一次，还不停就复位控制器。返回 false 表示仍然没有确认停下
bool storage_force_stop(void);
