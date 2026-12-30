// 与音频处理器（ADSP）对话，让它把麦克风的声音放进内存。只管消息的内容和顺序，不接触硬件，可以在电脑上测试。
//
// 消息格式叫 APR，走 GLINK 通道 "apr_audio_svc"。用到 ADSP 里的四个服务：
//   核心  报告是否就绪
//   AFE   音频接口：为编解码器的寄存器供电、供时钟，启动 TX_CODEC_DMA_TX_3 端口（本机两个麦克风都接在这里）
//   ADM   把端口的数据送给会话
//   ASM   会话：把数据写进我们的缓冲区，写满一段通知一次
// 编号和格式取自 Linux 的 sound/soc/qcom/qdsp6 和 include/linux/soc/qcom/apr.h。
// 处理环节都选“空”，这样不需要校准数据
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APR_MAX_MESSAGE 256u
#define APR_HEADER 20u

struct apr_message {
  uint8_t kind, service;        // kind：0 通知，1 回复，2 命令
  uint16_t source_port, target_port;
  uint32_t token, opcode;
  const uint8_t *payload;
  uint32_t size;                // payload 的字节数
};
// 返回写入的字节数，放不下时返回 0
uint32_t apr_encode(uint8_t *out, uint32_t capacity, const struct apr_message *message);
// 检查长度和版本。payload 指向 data 内部
bool apr_decode(const void *data, uint32_t size, struct apr_message *message);

// 启动按这个顺序，停止按相反的顺序撤销。MIC_AFE_FORMAT 之前要先设置编解码器的寄存器（TxMacro.h）
enum mic_step {
  MIC_STATE,                    // 只询问状态，没有副作用
  MIC_VOTE_MACRO, MIC_VOTE_CODEC,
  MIC_CLOCK_TX, MIC_CLOCK_TX_NPL, MIC_CLOCK_VA, MIC_CLOCK_VA_2X,
  MIC_AFE_FORMAT, MIC_AFE_START,
  MIC_MAP, MIC_OPEN, MIC_ROUTE_OPEN, MIC_ROUTE, MIC_FORMAT, MIC_RUN,
  MIC_STEPS
};
#define MIC_CODEC_READY MIC_AFE_FORMAT   // 到这一步之前的都完成后，编解码器的寄存器可以访问
const char *mic_step_name(enum mic_step step);

#define MIC_MAX_PERIODS 16u
struct mic_link {
  uint64_t buffer;              // ADSP 看到的地址，已经包含 SMMU 编号
  uint32_t period_bytes, periods;

  uint32_t adsp_state, vote[2]; // ADSP 的回答
  uint32_t map_handle;
  uint16_t copp;

  uint32_t serial;              // 第几条命令，写在标记的高 16 位里，等不及的那一次迟到的回答就不会被当成这一次的
  uint8_t service;              // 正在等的回答
  uint32_t expected, token;
  bool waiting;
  uint32_t status;              // 0 成功
  // 第几次录音，写在读取命令的标记里。停止的那一刻就换一个，之后才送到的那些段标记是旧的，不会当成新的一次的声音
  uint32_t generation;
  uint32_t lent;                // 哪几段交给了 ADSP 还没有写满，每段一位。全部是 0 就不会再有声音
  uint16_t lends;               // 一共交出去多少次，也写在标记里
  uint32_t issued[MIC_MAX_PERIODS];   // 每一段最近一次交出去时的标记。通知必须带着同一个标记，重复的就不会再算一次
  uint32_t stale;               // 收到的旧的或者重复的段数
  uint32_t strange;             // 不认识的消息数
  bool probing;                 // 正在试探，任何回答都算
  uint32_t answer, word;        // 试探得到的回答：编号、内容的第一个字
};
void mic_link_init(struct mic_link *link, uint64_t buffer, uint32_t period_bytes, uint32_t periods);
// 写出某一步的命令，同时记下要等的回答。undo 为真时是撤销这一步，不需要撤销的返回 0
uint32_t mic_request(struct mic_link *link, enum mic_step step, bool undo, uint8_t *out, uint32_t capacity);
// 没有等到回答时，这一步可能其实做成了。撤销它是否不需要回答里的编号，需要的只能留在那里
bool mic_undo_blind(enum mic_step step);
// 试探各个服务是否在运行。给它一条没有副作用的命令，不认识也会回答“不支持”；没有这个服务时 ADSP 直接丢弃，不作回答。
// 从本机的 ADSP 固件看到：八个服务依次建立，核心服务是最后一个，前面有一个失败就没有它；
// 询问状态（0x1290C）的命令在全部建立完成之前不会得到任何回答，询问版本（0x12905）的总是有回答
struct mic_probe { const char *name; uint8_t service; uint32_t opcode; };
enum { MIC_PROBE_VERSIONS, MIC_PROBE_STATE, MIC_PROBE_AFE, MIC_PROBE_AFE_STOP, MIC_PROBE_ASM, MIC_PROBE_ADM, MIC_PROBES = 10 };
extern const struct mic_probe mic_probes[MIC_PROBES];
uint32_t mic_ask(struct mic_link *link, unsigned probe, uint8_t *out, uint32_t capacity);

// 请 ADSP 填写第 index 段。没有单独的回答，写满后来 MIC_FILLED
uint32_t mic_read(struct mic_link *link, uint32_t index, uint8_t *out, uint32_t capacity);
// 上面的命令没有发出去。generation 是写命令时的 link->generation
void mic_read_failed(struct mic_link *link, uint32_t generation, uint32_t index);
// 系统停止录音了：已经交出去的各段从现在起都不算数，不用等停止命令走完
void mic_abandon(struct mic_link *link);

enum mic_event { MIC_NOTHING, MIC_ANSWER, MIC_FILLED };
// 处理收到的一条消息。MIC_ANSWER 时结果在 link->status；MIC_FILLED 时 *index 是写满的段，*bytes 是字节数
enum mic_event mic_receive(struct mic_link *link, const void *data, uint32_t size, uint32_t *index, uint32_t *bytes);

#ifdef __cplusplus
}
#endif
