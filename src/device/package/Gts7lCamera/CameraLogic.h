// 相机硬件的寄存器数值怎样算，不接触硬件，在 tests/ 里有电脑上的测试。
// 位的含义来自 Linux：i2c-qcom-cci.c、clk-rcg2.c、camss-csid-gen2.c、camss-csiphy-3ph-1-0.c（v6.12）
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// ---- CCI：相机专用的 I2C 控制器。命令按 32 位写进队列 ----
enum { CCI_WORDS = 5 };
// 向寄存器写 1 或 2 个字节；bytes 为 0 时只发送寄存器地址（读之前用）。返回字数
unsigned cci_write(uint8_t slave, uint16_t address, uint16_t value, unsigned bytes, uint32_t words[CCI_WORDS]);
unsigned cci_read(uint8_t slave, unsigned bytes, uint32_t words[CCI_WORDS]);
uint16_t cci_value(uint32_t word, unsigned bytes);          // 读到的第一个字里，最低字节不是数据

// ---- 时钟：half_divider 是分频数的两倍，2 表示不分频 ----
uint32_t source_config(unsigned source, unsigned half_divider);

// ---- 供电档位和总线带宽 ----
// RPMh 的档位表每项 2 字节，从低到高，末尾用 0 补齐。返回第一个不低于 least 的序号，没有时返回 -1
int level_index(const uint8_t *table, uint32_t length, uint32_t least);
// 总线上已经有屏幕的票，相机的加在上面，不能取代它。每一项最多 14 位；第 30 位立刻生效，第 29 位有效
uint32_t bus_vote_add(uint32_t before, uint32_t ours);
bool bus_vote_same(uint32_t a, uint32_t b);                 // 只比较内容，不看第 30 位
// 相机借用的一份：总线带宽或供电档位。写入可能得不到确认，那时不知道硬件有没有收到。猜「有」，再打开时可能少了带宽；
// 猜「没有」，会在残留的值上又加一次。所以把有和没有时各是什么值都记下，下次先读回来对照。两个都对不上，说明别人也改过，那就分不清
enum loan_state { LOAN_NONE, LOAN_HELD, LOAN_UNKNOWN };
struct loan { uint32_t without, with; uint8_t state; };
void loan_try(struct loan *l, bool take, uint32_t now, uint32_t then);           // 马上要把 now 改成 then。写完之前算不知道
void loan_tried(struct loan *l, bool take, bool confirmed);
bool loan_settle(struct loan *l, bool read, uint32_t now);                       // read 为假：读不到。返回假：还是不知道。供电档位这时不能借也不能还

// 总线上的份额。「借到了」是上次的结论，每次都要再读：读不到就不知道带宽够不够，不能启动，也不能归还。
// 读到的正好是我们留下的那个值，才知道里面有我们的一份，才能减。别的值来源不明，可能已经被重新算过，减掉的会是别人的，所以关闭时原样留着。
// 那时我们的一份也许还在里面。每次打开都再加的话会越积越多，所以先和第一次被改之前的总数（enough）比：够了就不加，哪一项不够只补哪一项。
// 这样最多多占一份。平板上只有相机改这几票（见 CameraPower.cpp），平时走不到这里
struct bus_share { struct loan loan; uint32_t enough; };                        // enough 为 0：从来没有被别人改过
// 已经是要的样子；要写 *command，写完调用 loan_tried；读不到，不能写；来源不明，关闭时不动它；来源不明，但是够用，打开时不加
enum share_step { SHARE_DONE, SHARE_WRITE, SHARE_STUCK, SHARE_LEFT, SHARE_ENOUGH };
enum share_step bus_share_add(struct bus_share *s, bool read, uint32_t now, uint32_t wanted, uint32_t *command);
enum share_step bus_share_remove(struct bus_share *s, bool read, uint32_t now, uint32_t *command);

// ---- CSID ----
enum { CSI_RAW10 = 0x2b };
uint32_t csid_receiver(unsigned lanes, unsigned phy);       // 各条数据线按顺序接
uint32_t csid_stream(unsigned data_type);                   // 虚拟通道 0，原样输出，不含开始位

// ---- 缓冲区的轮换。硬件一次记住两个地址，写完一个就自动用下一个 ----
struct frame_queue { int8_t writing, next; };
// 写完一帧。返回写好的缓冲区，next 空出来等待补充
int frame_done(struct frame_queue *q);

// ---- 断流之后的恢复。时间都是纳秒 ----
// 晚了一帧以上，或者一直不来，都不知道硬件已经用掉了几个地址，只能让接收端重新开始。每次重启后的第一帧可能不完整，不能交出去。
// 重启的次数有限，连续 RECOVERY_GOOD 帧正常之后重新计数；到头了就放弃，由使用者重新打开相机
enum recovery_step { RECOVERY_WAIT, RECOVERY_SKIP, RECOVERY_DELIVER, RECOVERY_RESTART, RECOVERY_GIVE_UP };
enum { RECOVERY_TRIES = 5, RECOVERY_GOOD = 30 };
struct recovery { uint64_t last; uint32_t tries, good; bool first, failed; };
void recovery_started(struct recovery *r, uint64_t now, bool ok);                // 开始之后，以及每次重启之后。ok 为假表示没有启动成功
// done：刚写完一帧；period：一帧最长需要多久
enum recovery_step recovery_look(struct recovery *r, uint64_t now, bool done, uint64_t period);

// ---- 在 SMMU 登记设备编号 ----
// 每个编号有上下两半，相差 half，可以合成一项，也可以分成两项。平板的固件会拒绝其中一些，所以可能只成功一部分。
// 已经登记的要记着：硬件里它们还在，再试时会被当成别人的
struct stream_claim { uint16_t stream; bool needed, lower, upper; };
typedef bool (*claim_place)(void *context, uint16_t stream, uint16_t mask, int attempts);
bool claim_streams(struct stream_claim *claims, unsigned count, uint16_t half, claim_place place, void *context);      // 需要的都登记好了
void claim_lost(struct stream_claim *claims, unsigned count, uint16_t half, uint16_t stream, uint16_t mask);           // 这一项在硬件里已经不见了

// 登记表里的一项还是不是我们写的。match：匹配哪些编号；target：用哪张映射表。都是寄存器里的原样
enum entry_state { ENTRY_OURS, ENTRY_AWAY, ENTRY_GONE };         // 还是；编号还是我们的，却指向别处；编号已经不是我们的
enum entry_state entry_look(uint32_t match, uint32_t target, uint32_t our_match, uint32_t our_target);
// 硬件用某个编号访问内存时会走到哪里。match 和 target 是整张登记表：没有一项匹配；只有一项，用的是我们的表；只有一项，用别的表或者不经映射；不止一项
enum stream_state { STREAM_NONE, STREAM_OURS, STREAM_ELSEWHERE, STREAM_TWICE };
enum stream_state stream_look(const uint32_t *match, const uint32_t *target, unsigned entries, uint16_t stream, uint32_t our_target);
// 需要的编号是不是都走到我们的表。missing：还没有登记的也可以，用在登记之前。bad：第一个不行的编号，都行时是 0
bool streams_ours(const uint32_t *match, const uint32_t *target, unsigned entries, const struct stream_claim *claims, unsigned count, uint16_t half, uint32_t our_target,
                  bool missing, uint16_t *bad);
// 每次打开相机时，按刚读到的内容决定怎么做
struct mapping {
  bool table;                                                    // 映射表启用过，而且还是我们写的那张
  bool complete;                                                 // 上次已经全部登记好，现在一项也没有少
  unsigned placed, away;                                         // 还在的登记有几项，其中几项指向别处
  unsigned failures;                                             // 启用映射表失败过几次
};
enum { MAPPING_FAILURES = 3 };                                   // 失败的一次可能占掉一张表，不能一直试。成功的不算，丢了可以一直重来
enum mapping_step { MAPPING_READY, MAPPING_PLACE, MAPPING_PROGRAM, MAPPING_REFUSE };      // 什么也不用做；补登记；先启用一张表，再登记；不能开始
enum mapping_step mapping_decide(const struct mapping *m);

// ---- 检查收到的数据 ----
// 开始前缓冲区填满 fill。每行可能连续存放，也可能补齐到 16 字节，看超出连续长度的部分有没有被写过。返回每行的字节数
uint32_t received_row(const uint8_t *data, uint32_t width, uint32_t height, uint8_t fill);
// mean：2×2 里四个位置各自的平均值，10 位。detail：同色的左右两个像素平均差多少，单位是十分之一，画面越清晰、噪点越多就越大
struct raw_summary { uint16_t mean[4], low, high, detail; };
struct raw_summary raw_look(const uint8_t *data, uint32_t width, uint32_t height, uint32_t row);

// 一帧的总行数，由它决定帧率。rate 是每千秒多少帧；lines_30 是每秒 30 帧时的，最多加倍，也就是最低 15 帧
uint32_t frame_lines_for(uint32_t lines_30, uint32_t rate);
// 曝光不能超过一帧的行数，也不能是 0
uint32_t exposure_limit(uint32_t lines, uint32_t frame_lines, uint32_t margin);
#ifdef __cplusplus
}
#endif
