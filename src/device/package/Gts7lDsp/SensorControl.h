// 一个传感器的采样率：系统要多少、最后一次请求了多少、传感器确认了多少，是三回事。请求可能发不出去、被拒绝、没有回答，
// 接受以后也可能不照做。这里只管什么时候该再请求一次，不发消息。时间的单位是毫秒。
// 只用 C，在 tests/ 里有电脑上的测试
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum {
  SENSOR_ANSWER_WAIT = 3000,                  // 请求以后这么久没有回答，算失败
  SENSOR_RETRY_FIRST = 1000, SENSOR_RETRY_LAST = 32000,   // 失败以后隔多久再请求，每次加倍
  SENSOR_STOP_LATE = 1000,                    // 停下得到确认以后，路上的读数最多晚这么久
  SENSOR_SILENCE = 5000,                      // 正在采样却这么久没有读数，算没有照做。最慢是每秒 5 次
};
// 全部为 0 表示刚启动：停着，没有请求过
struct sensor_control {
  uint32_t hertz;                             // 传感器确认过的采样率，0 是停着
  uint32_t asked, transaction;                // 最后一次请求的采样率和编号
  uint32_t failures;                          // 从上一次正常以来失败的次数
  uint8_t waiting, doubtful;                  // 在等回答；不知道传感器现在是不是 hertz
  uint64_t askedAt, retry, confirmedAt, sampledAt;
};
enum sensor_problem { SENSOR_FINE, SENSOR_NO_ANSWER, SENSOR_STILL_RUNNING, SENSOR_SILENT };

// 现在要不要请求 wanted。steady 表示采样时应当一直有读数，有变化才报告的传感器不算。problem 是这一次新发现的问题
int sensor_control_due(struct sensor_control *c, uint32_t wanted, int steady, uint64_t now, enum sensor_problem *problem);
// 发出请求之前调用，回答可能马上就来
void sensor_control_ask(struct sensor_control *c, uint32_t wanted, uint32_t transaction, uint64_t now);
// 有了结果。没有发出去也算失败。不是正在等的那一次时返回 0
int sensor_control_result(struct sensor_control *c, uint32_t transaction, int accepted, uint64_t now);
void sensor_control_error(struct sensor_control *c, uint64_t now);       // 接受以后又报告出错
void sensor_control_sample(struct sensor_control *c, uint64_t now);      // 收到一个读数

// 查找一个传感器。刚启动时它们还没有就绪，前一分钟每 5 秒问一次；之后仍然问下去，隔得越来越久，最长 10 分钟
enum { SENSOR_SEARCH_FAST = 5000, SENSOR_SEARCH_EAGER = 60000, SENSOR_SEARCH_LAST = 600000 };
struct sensor_search { uint64_t since, next; uint32_t pause; };            // 全部为 0 表示还没有开始找
// 现在要不要问。missing 不为 0 表示找了一分钟还没有，只在那时报告一次
int sensor_search_due(struct sensor_search *s, uint64_t now, int *missing);
void sensor_search_unsent(struct sensor_search *s, uint64_t now);          // 刚才那一次没有发出去，不算，很快再问

#ifdef __cplusplus
}
#endif
