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
enum { BT_COMPLETE = 0x0e, BT_STATUS = 0x0f, BT_VENDOR = 0xff, BT_CONNECTED = 0x03, BT_DISCONNECTED = 0x05, BT_HARDWARE_ERROR = 0x10, BT_VOICE_CONNECTED = 0x2c, BT_LE_EVENT = 0x3e, BT_LE_CONNECTED = 0x01, BT_LE_CONNECTED_MORE = 0x0a };
enum { BT_RESET = 0x0c03, BT_READ_FAULTY = 0x0c5a, BT_WRITE_FAULTY = 0x0c5b, BT_READ_COMMANDS = 0x1002, BT_READ_LE_FEATURES = 0x2003, BT_READ_PERIODIC_LIST = 0x204a, BT_LE_SCAN = 0x200c, BT_READ_VERSION = 0x1001, BT_READ_ADDRESS = 0x1009, QCA_PATCH = 0xfc00, QCA_LOGGING = 0xfc17, QCA_SPEED = 0xfc48 };
enum { BT_PACKET_BYTES = 2052, BT_ANSWER_BYTES = 260, BT_COMMAND_BYTES = 260 };

struct bt_framer { uint32_t have, lost; uint8_t packet[BT_PACKET_BYTES]; };
// 收下一个字节。一个包完整时返回它的长度，内容在 packet 里，下次调用前有效；否则返回 0。认不出的字节丢掉并计入 lost
uint32_t bt_frame(struct bt_framer *framer, uint8_t byte);

// 组成一条命令，返回总长度
uint32_t bt_command(uint8_t out[BT_COMMAND_BYTES], uint16_t opcode, const void *parameters, uint8_t length);
// 事件是不是对这条命令的回答。status 是结果，0 表示成功。标准命令的回答里都有结果，没有的是不完整的，按失败处理；厂商命令的不一定有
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

// ---- 在系统和芯片之间搬运 ----
// 串口只由一个线程使用。发送、接收和交给系统轮流进行，每一步都不等待，一个停住时不挡住另外两个。
// 系统来不及读时，包先放在 waiting 里；放满以后不再从芯片收，串口的流控会让芯片等待，所以不会丢
enum { BT_WAITING = 8, BT_WAITING_ANSWERS = 2 };                       // 最后两个位置留给 bt_answer 的回答，否则芯片的包放满以后，系统的命令也发不出去
struct bt_relay {
  uint32_t first, count;
  struct { uint32_t length; uint8_t bytes[BT_PACKET_BYTES]; } waiting[BT_WAITING];
  bool connected;                                                      // 由使用者填写：系统的蓝牙服务已经连接
  bool owes;                                                           // 芯片在问能不能发送，等串口空出来时回答
  bool blocked;                                                        // 系统来不及读
  bool clearing, asked;                                                // 正在和前一个连接划清界限，见 bt_relay_restart；已经发出复位命令
  bool failed;                                                         // 芯片没有按时回答，或者没有复位成功，所以没有分界。使用者要重启芯片，再调用 bt_relay_revive
  uint32_t resets;                                                     // 发给了芯片、还没有回答的复位命令，包括系统自己发的
  uint64_t limit;                                                      // 最晚什么时候回答
  uint32_t links, stalls, longest;                                     // 连着几个设备；系统来不及读的次数，最长的一次有多少毫秒
  uint64_t moved, blocked_since;                                       // 毫秒
};
struct bt_relay_port {
  uint32_t (*from_system)(uint8_t **packet);                           // 系统发来的下一个完整的包，返回长度，没有时为 0
  uint32_t (*from_chip)(uint8_t **packet);
  bool (*sending)(void);                                               // 串口还没有发完上一个包
  void (*send)(const uint8_t *packet, uint32_t length);                // 开始发送，不等发完
  bool (*deliver)(const uint8_t *packet, uint32_t length);             // 交给系统。返回 false 表示系统来不及读，稍后再试
};
// 蓝牙服务断开了：丢掉要交给它的包，然后给芯片发一条复位命令。命令按次序执行，所以复位的回答之前的内容都属于前一个连接，全部丢掉；
// 只有完整而且成功的回答才算数：拒绝、“已经开始”（BT_STATUS，结果 0）都不是分界。
// 其中没收完的包也要接着收完，只清掉已有的一半，后一半会被当成新的包。这期间不取系统的命令，新的连接要等到划清以后才开始
enum { BT_RESET_LIMIT = 2000 };                                        // 毫秒，和 Linux 等一条命令的时间相同
void bt_relay_restart(struct bt_relay *relay);
// 芯片已经断电重启，以前的内容都不会再来。report：告诉系统芯片出过错（标准的“硬件错误”事件），它要重新初始化
void bt_relay_revive(struct bt_relay *relay, bool report);
uint32_t bt_relay_step(struct bt_relay *relay, const struct bt_relay_port *port, uint64_t now);   // 返回之后等几毫秒，0 表示马上再来

// 串口没有接中断，只能询问有没有收到数据。有来往时每毫秒一次，安静以后逐级放慢，收到的第一个包最多晚这么久。
// 只影响芯片到系统的方向：系统发来数据时，使用者会马上叫醒这个线程。连着设备时最慢 4 毫秒，键盘和鼠标停一会儿再用时感觉不到
enum { BT_SLOWEST = 10, BT_SLOWEST_LINKED = 4 };
uint32_t bt_pause(uint64_t quiet, uint32_t links);                     // quiet 是已经安静了多少毫秒
#ifdef __cplusplus
}
#endif
