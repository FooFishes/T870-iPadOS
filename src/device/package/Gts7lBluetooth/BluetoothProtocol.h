// 蓝牙芯片 QCA6390 的协议部分：拆分串口数据、准备固件，以及让系统把它当成博通芯片。
// 不接触硬件，可以在电脑上测试
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// 串口上每个包的第一个字节是类型
enum { BT_COMMAND = 1, BT_DATA = 2, BT_VOICE = 3, BT_EVENT = 4, BT_STREAM = 5, BT_SLEEP = 0xfe, BT_WAKE = 0xfd, BT_AWAKE = 0xfc };
enum { BT_COMPLETE = 0x0e, BT_STATUS = 0x0f, BT_VENDOR = 0xff };
enum { BT_RESET = 0x0c03, BT_READ_FAULTY = 0x0c5a, BT_WRITE_FAULTY = 0x0c5b, BT_READ_COMMANDS = 0x1002, BT_READ_LE_FEATURES = 0x2003, BT_READ_PERIODIC_LIST = 0x204a, BT_LE_SCAN = 0x200c, BT_READ_VERSION = 0x1001, BT_READ_ADDRESS = 0x1009, QCA_PATCH = 0xfc00, QCA_LOGGING = 0xfc17, QCA_SPEED = 0xfc48 };
enum { BT_PACKET_BYTES = 2052, BT_ANSWER_BYTES = 260, BT_COMMAND_BYTES = 260 };

struct bt_framer { uint32_t have, lost; uint8_t packet[BT_PACKET_BYTES]; };
// 收下一个字节。一个包完整时返回它的长度，内容在 packet 里，下次调用前有效；否则返回 0。认不出的字节丢掉并计入 lost
uint32_t bt_frame(struct bt_framer *framer, uint8_t byte);

// 组成一条命令，返回总长度
uint32_t bt_command(uint8_t out[BT_COMMAND_BYTES], uint16_t opcode, const void *parameters, uint8_t length);
// 事件是不是对这条命令的回答。status 是结果，0 表示成功
bool bt_answers(const uint8_t *event, uint32_t length, uint16_t opcode, uint8_t *status);

// ---- 高通芯片的固件 ----
enum { QCA_SPEED_3200000 = 17, QCA_SEGMENT = 243 };
enum { QCA_TELL_VERSION = 0x19, QCA_SEND = 0x1e };
// 芯片对 QCA_PATCH 命令的回答：较早的芯片用厂商事件，QCA6390 放在命令的回答里。kind 是所问的内容，result 为 0 表示成功
bool qca_answers(const uint8_t *event, uint32_t length, uint8_t kind, uint8_t *result);
struct qca_version { uint32_t product; uint16_t patch, rom; uint32_t chip; };
bool qca_read_version(const uint8_t *event, uint32_t length, struct qca_version *out);
uint8_t qca_file_version(const struct qca_version *version);           // 固件文件名里的数字，本机是 0x20

// 检查文件的格式和长度。silent 表示除最后一段外，芯片不回答
bool qca_patch_valid(const uint8_t *file, size_t length, bool *silent);
// 写入地址和速率，关闭“串口空闲时睡眠”。地址按平常的书写顺序
bool qca_settings_prepare(uint8_t *file, size_t length, const uint8_t address[6], uint8_t speed);
// 第 at 字节起的一段组成命令参数，返回这一段的长度，0 表示已经发完
uint8_t qca_segment(const uint8_t *file, size_t length, size_t at, uint8_t parameters[QCA_SEGMENT + 2]);

// ---- 对系统的一面 ----
// 系统的程序只认识博通芯片。博通专用的命令由这里回答“不支持”，芯片不会收到：回答成功的话，系统会接着读结果，还会以为这些功能可用。
// 返回事件的长度，0 表示应当交给芯片。
// “出错的语音数据怎样上报”这一项设置，系统初始化时一定要写，而芯片不支持，也由这里回答。
// 系统用旧式的低功耗广播和扫描命令。芯片只要收到过一条“扩展广播”类的命令，就会拒绝这些旧式命令（蓝牙规范第 4 卷 E 部分 3.1.1），
// 而系统初始化时会读周期广播列表的大小，正是这一类：由这里回答 0
uint32_t bt_answer(const uint8_t *command, uint32_t length, uint8_t event[BT_ANSWER_BYTES]);
// 系统的标准命令发给芯片之前，去掉博通的附加内容：开始扫描时，“过滤重复”只有 0 和 1 两种标准取值，系统会加上别的标志位
void bt_adapt(uint8_t *command, uint32_t length);
void bt_disguise(uint8_t *event, uint32_t length);                     // 芯片的事件交给系统之前，改掉厂商和支持的命令，去掉扩展广播和周期广播功能
#ifdef __cplusplus
}
#endif
