// 传感器处理器上的 Sensor Core：QMI 服务 400，里面是 protobuf 消息。先按数据类型查出传感器的编号（SUID），再请求数据。
// 消息编号和字段见高通公开的 qualcomm/sensinghub（apis/proto/*.proto），QMI 外层见 libqmi 的 qmi-service-ssc.json。
// 只用 C，在 tests/ 里有电脑上的测试
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum {
  SENSOR_SERVICE = 400, SENSOR_REQUEST = 0x20, SENSOR_REPORT_SMALL = 0x21, SENSOR_REPORT_LARGE = 0x22,
  SENSOR_DISABLE = 10, SENSOR_ATTRIBUTES_REQUEST = 1, SENSOR_ATTRIBUTES = 128, SENSOR_ERROR = 130,
  SENSOR_FIND_REQUEST = 512, SENSOR_FOUND = 768,             // 发给 SUID 查询
  SENSOR_STREAM = 513, SENSOR_ON_CHANGE = 514,               // 按频率采样、有变化时才报告
  SENSOR_CONFIGURED = 768, SENSOR_SAMPLE = 1025,
  SENSOR_VALUES = 16, SENSOR_FOUND_MOST = 8,
};
struct sensor_id { uint64_t low, high; };
static const struct sensor_id sensor_directory = {0xababababababababull, 0xababababababababull};

// 生成一条完整的 QMI 请求，返回长度，放不下时返回 0。payload 是内层消息，可以为空
size_t sensor_request(uint8_t *out, size_t room, uint32_t transaction, const struct sensor_id *id, uint32_t message, const uint8_t *payload, size_t bytes);
size_t sensor_find_payload(uint8_t *out, size_t room, const char *type);     // 查询某种数据类型，例如 accel
size_t sensor_rate_payload(uint8_t *out, size_t room, uint32_t hertz);

struct sensor_event { struct sensor_id id; uint32_t message; uint64_t ticks; const uint8_t *payload; size_t bytes; };
// 拆开一条报告（QMI 的内容部分），每个事件调用一次。返回事件数，格式不对时返回 -1
int sensor_report(const uint8_t *fields, size_t bytes, void (*each)(void *context, const struct sensor_event *e), void *context);

// 一条 QMI 消息里有没有读数。只有读数的可以在来不及处理时丢掉，混着别的内容的不能
enum sensor_content { SENSOR_NO_SAMPLES, SENSOR_ONLY_SAMPLES, SENSOR_MIXED };
enum sensor_content sensor_content(const uint8_t *data, size_t bytes);

// 内层消息
unsigned sensor_found(const uint8_t *payload, size_t bytes, char *type, size_t room, struct sensor_id *ids);   // 返回个数，最多 SENSOR_FOUND_MOST
struct sensor_sample { uint32_t count, status; uint32_t bits[SENSOR_VALUES]; };                                // bits 是 float 的二进制内容
int sensor_sample(const uint8_t *payload, size_t bytes, struct sensor_sample *out);
struct sensor_attributes { char name[32], vendor[32], type[32]; int available, stream; uint32_t rates; uint32_t rateBits[16]; };
int sensor_attributes(const uint8_t *payload, size_t bytes, struct sensor_attributes *out);
uint32_t sensor_error(const uint8_t *payload, size_t bytes);

// 系统要求的间隔（微秒，0 表示不需要）换成采样率。传感器会选不低于它的最近一档；太快太慢都没有用，限制在 5 到 200 赫兹
uint32_t sensor_hertz(uint32_t microseconds);

// 传感器报告里的时间是 19.2 MHz 的系统计数器。内核时间的快慢可以不同（iPadOS 要 24 MHz），所以都换成纳秒再比较
uint64_t sensor_nanoseconds(uint64_t ticks);

// 报告里的时间和内核时间差一个固定的数，这个数事先不知道。消息在路上只会变晚，所以见过的最小差值最接近它。
// 参数和结果都是纳秒；返回测量时的内核时间，不会晚于 now
struct sensor_clock { int known; uint64_t offset; };
uint64_t sensor_time(struct sensor_clock *c, uint64_t now, uint64_t measured);

// float 的二进制内容换成千分之一为单位的整数，超出范围时取边界。内核日志不能打印小数
int32_t sensor_milli(uint32_t bits);

#ifdef __cplusplus
}
#endif
