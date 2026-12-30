#include "MicLink.h"

enum { KIND_REPLY = 1, KIND_COMMAND = 2 };
enum { DOMAIN_ADSP = 4, DOMAIN_US = 5 };
enum { CORE = 3, AFE = 4, ASM = 7, ADM = 8 };

enum {
  BASIC_RESULT = 0x000110E8,        // 多数命令的回答：命令编号、结果
  CORE_GET_VERSIONS = 0x00012905, CORE_GET_STATE = 0x0001290C, CORE_STATE = 0x0001290D,
  AFE_START = 0x000100E5, AFE_STOP = 0x000100E6, AFE_PORT_SET = 0x000100EF, AFE_SERVICE_SET = 0x000100F3,
  AFE_VOTE = 0x000100F4, AFE_VOTED = 0x000100F5, AFE_UNVOTE = 0x000100F6,
  ADM_OPEN = 0x00010326, ADM_OPENED = 0x00010329, ADM_CLOSE = 0x00010327, ADM_ROUTE = 0x00010325,
  ASM_CLOSE = 0x00010BCD, ASM_PAUSE = 0x00010BD3, ASM_SET_ENCODER = 0x00010C10,
  ASM_MAP = 0x00010D92, ASM_MAPPED = 0x00010D93, ASM_UNMAP = 0x00010D94,
  ASM_OPEN_READ = 0x00010DB4, ASM_RUN = 0x00010DAA, ASM_READ = 0x00010DAC, ASM_READ_DONE = 0x00010D9A,
  ASM_READ_ENDED = 0x00010BDD,      // 停止时的“数据到此为止”，没有内容，不需要回答
};
enum { MODULE_AUDIO_INTERFACE = 0x0001020C, PARAM_CODEC_DMA = 0x000102B8, MODULE_CLOCK = 0x0001028F, PARAM_CLOCK = 0x00010290 };
enum { NO_PORT_PROCESSING = 0x00010312, NO_STREAM_PROCESSING = 0x00010C68, FORMAT_PCM = 0x00010DA5, PARAM_ENCODER = 0x00010DA3 };
enum { PORT = 0xB037 };             // TX_CODEC_DMA_TX_3
enum { SESSION = 1, STREAM = 1, SESSION_PORT = SESSION << 8 | STREAM };
enum { RATE = 48000, BITS = 16, CHANNELS = 2, CODEC_CLOCK = 19200000 };
enum { FRONT_LEFT = 1, FRONT_RIGHT = 2 };

// 依次写入小端数字
struct writer { uint8_t *at, *end; bool full; };
static void put8(struct writer *w, uint32_t value)
{
  if (w->at == w->end) { w->full = true; return; }
  *w->at++ = (uint8_t)value;
}
static void put16(struct writer *w, uint32_t value) { put8(w, value); put8(w, value >> 8); }
static void put32(struct writer *w, uint32_t value) { put16(w, value); put16(w, value >> 16); }

static uint32_t get16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return get16(p) | get16(p + 2) << 16; }

uint32_t apr_encode(uint8_t *out, uint32_t capacity, const struct apr_message *m)
{
  struct writer w = {out, out + capacity, false};
  uint32_t total = APR_HEADER + m->size;
  // 版本 0，头部长度以 4 字节为单位
  put16(&w, (uint32_t)m->kind << 8 | APR_HEADER / 4 << 4);
  put16(&w, total);
  put8(&w, m->service); put8(&w, DOMAIN_US); put16(&w, m->source_port);
  put8(&w, m->service); put8(&w, DOMAIN_ADSP); put16(&w, m->target_port);
  put32(&w, m->token);
  put32(&w, m->opcode);
  for (uint32_t i = 0; i < m->size; i++) put8(&w, m->payload[i]);
  return w.full || total > 0xFFFF ? 0 : total;
}

bool apr_decode(const void *data, uint32_t size, struct apr_message *m)
{
  const uint8_t *p = data;
  if (size < APR_HEADER) return false;
  uint32_t field = get16(p), header = (field >> 4 & 0xF) * 4, total = get16(p + 2);
  // 我们发的是版本 0；Linux 收的时候也接受版本 1
  if ((field & 0xF) > 1 || header < APR_HEADER || total < header || total > size) return false;
  *m = (struct apr_message){
    .kind = field >> 8 & 3, .service = p[4], .source_port = (uint16_t)get16(p + 6), .target_port = (uint16_t)get16(p + 10),
    .token = get32(p + 12), .opcode = get32(p + 16), .payload = p + header, .size = total - header,
  };
  return p[5] == DOMAIN_ADSP;
}

const char *mic_step_name(enum mic_step step)
{
  static const char *const names[] = {
    "core state", "macro vote", "codec vote", "TX clock", "TX NPL clock", "VA clock", "VA 2x clock", "port format", "port start",
    "map buffer", "open stream", "open device", "route", "stream format", "run",
  };
  _Static_assert(sizeof(names) / sizeof(names[0]) == MIC_STEPS, "每一步都要有名称");
  return step < MIC_STEPS ? names[step] : "?";
}

void mic_link_init(struct mic_link *link, uint64_t buffer, uint32_t period_bytes, uint32_t periods)
{
  *link = (struct mic_link){.buffer = buffer, .period_bytes = period_bytes, .periods = periods < MIC_MAX_PERIODS ? periods : MIC_MAX_PERIODS};
}

static uint32_t next_token(struct mic_link *link, uint32_t token) { return (++link->serial & 0xFFFF) << 16 | token; }
// 读取命令的标记：第几次录音（12 位）、第几次交出去（16 位）、哪一段（4 位）
static uint32_t read_token(const struct mic_link *link, uint32_t index) { return link->generation << 20 | (uint32_t)link->lends << 4 | index; }
static bool current(const struct mic_link *link, uint32_t token, uint32_t index)
{
  return link->lent >> index & 1 && token == link->issued[index] && token >> 20 == (link->generation & 0xFFF);
}

bool mic_undo_blind(enum mic_step step)
{
  return step != MIC_VOTE_MACRO && step != MIC_VOTE_CODEC && step != MIC_MAP && step != MIC_ROUTE_OPEN;
}

uint32_t mic_request(struct mic_link *link, enum mic_step step, bool undo, uint8_t *out, uint32_t capacity)
{
  static const uint16_t clocks[] = {0x30C, 0x30D, 0x30B, 0x310};
  uint8_t body[APR_MAX_MESSAGE];
  struct writer w = {body, body + sizeof(body), false};
  struct apr_message m = {.kind = KIND_COMMAND, .token = step + 1, .payload = body};
  uint32_t answer = BASIC_RESULT;

  switch (step) {
  case MIC_STATE:
    if (undo) return 0;
    m.service = CORE; m.opcode = CORE_GET_STATE; answer = CORE_STATE;
    break;
  case MIC_VOTE_MACRO:
  case MIC_VOTE_CODEC: {
    uint32_t which = step - MIC_VOTE_MACRO;
    m.service = AFE; m.opcode = undo ? AFE_UNVOTE : AFE_VOTE;
    put32(&w, 3 + which);             // 3 是 macro 寄存器，4 是数字编解码器
    if (undo) put32(&w, link->vote[which]);
    else {
      static const char name[8] = "gts7l";     // 只用来在 ADSP 里区分是谁的请求
      for (uint32_t i = 0; i < sizeof(name); i++) put8(&w, (uint8_t)name[i]);
      answer = AFE_VOTED;
    }
    break;
  }
  case MIC_CLOCK_TX:
  case MIC_CLOCK_TX_NPL:
  case MIC_CLOCK_VA:
  case MIC_CLOCK_VA_2X:
    m.service = AFE; m.opcode = AFE_SERVICE_SET;
    put32(&w, 12 + 20); put32(&w, 0); put32(&w, 0); put32(&w, 0);           // 参数紧跟在后面，不另用内存
    put32(&w, MODULE_CLOCK); put32(&w, PARAM_CLOCK); put16(&w, 20); put16(&w, 0);
    put32(&w, 1); put32(&w, clocks[step - MIC_CLOCK_TX]); put32(&w, undo ? 0 : CODEC_CLOCK);
    put16(&w, 1); put16(&w, 0);                                             // 不与其他时钟耦合，默认时钟源
    put32(&w, !undo);
    break;
  case MIC_AFE_FORMAT:
    if (undo) return 0;
    m.service = AFE; m.opcode = AFE_PORT_SET;
    put16(&w, PORT); put16(&w, 12 + 16); put32(&w, 0); put32(&w, 0); put32(&w, 0);
    put32(&w, MODULE_AUDIO_INTERFACE); put32(&w, PARAM_CODEC_DMA); put16(&w, 16); put16(&w, 0);
    put32(&w, 1); put32(&w, RATE); put16(&w, BITS); put16(&w, 0); put16(&w, CHANNELS);
    put16(&w, 3);                                                           // 解调器 0 和 1
    break;
  case MIC_AFE_START:
    m.service = AFE; m.opcode = undo ? AFE_STOP : AFE_START;
    put16(&w, PORT); put16(&w, 0);
    break;
  case MIC_MAP:
    m.service = ASM; m.opcode = undo ? ASM_UNMAP : ASM_MAP;
    m.token = SESSION << 8 | 1;                                             // 1 表示录音方向
    if (undo) { put32(&w, link->map_handle); break; }
    put16(&w, 3); put16(&w, 1); put32(&w, 0);                               // 4 KiB 页的共享内存，一个区域
    put32(&w, (uint32_t)link->buffer); put32(&w, (uint32_t)(link->buffer >> 32));
    put32(&w, (link->period_bytes * link->periods + 4095) & ~4095u);
    answer = ASM_MAPPED;
    break;
  case MIC_OPEN:
    m.service = ASM; m.source_port = m.target_port = SESSION_PORT; m.opcode = undo ? ASM_CLOSE : ASM_OPEN_READ;
    if (undo) break;
    mic_abandon(link);
    link->lent = 0;
    put32(&w, 0); put32(&w, 0); put32(&w, NO_STREAM_PROCESSING); put32(&w, FORMAT_PCM); put16(&w, BITS); put16(&w, 0);
    break;
  case MIC_ROUTE_OPEN:
    m.service = ADM; m.opcode = undo ? ADM_CLOSE : ADM_OPEN;
    m.source_port = PORT; m.target_port = undo ? link->copp : PORT;
    if (undo) break;
    put16(&w, 0); put16(&w, 2); put16(&w, PORT); put16(&w, 0);              // 2 是现场录音
    put32(&w, NO_PORT_PROCESSING); put16(&w, CHANNELS); put16(&w, BITS); put32(&w, RATE);
    put8(&w, FRONT_LEFT); put8(&w, FRONT_RIGHT); for (int i = 0; i < 6; i++) put8(&w, 0);
    answer = ADM_OPENED;
    break;
  case MIC_ROUTE:
    if (undo) return 0;
    m.service = ADM; m.opcode = ADM_ROUTE;
    put32(&w, 1); put32(&w, 1);                                             // 录音矩阵，一个会话
    put16(&w, SESSION); put16(&w, 1); put16(&w, link->copp); put16(&w, 0);
    break;
  case MIC_FORMAT:
    if (undo) return 0;
    m.service = ASM; m.source_port = m.target_port = SESSION_PORT; m.opcode = ASM_SET_ENCODER;
    put32(&w, PARAM_ENCODER); put32(&w, 28); put32(&w, 0); put32(&w, 20);   // 每段的帧数由缓冲区大小决定
    put16(&w, CHANNELS); put16(&w, BITS); put32(&w, RATE); put16(&w, 1); put16(&w, 0);
    put8(&w, FRONT_LEFT); put8(&w, FRONT_RIGHT); for (int i = 0; i < 6; i++) put8(&w, 0);
    break;
  case MIC_RUN:
    m.service = ASM; m.source_port = m.target_port = SESSION_PORT; m.opcode = undo ? ASM_PAUSE : ASM_RUN;
    if (!undo) { put32(&w, 0); put32(&w, 0); put32(&w, 0); }                // 立即开始
    break;
  default:
    return 0;
  }
  m.size = (uint32_t)(w.at - body);
  m.token = next_token(link, m.token);
  uint32_t length = w.full ? 0 : apr_encode(out, capacity, &m);
  link->service = m.service;
  link->token = m.token;
  link->expected = answer == BASIC_RESULT ? m.opcode : answer;
  link->status = 0;
  link->probing = false;
  link->waiting = length != 0;
  return length;
}

// 服务编号见 Linux 的 include/dt-bindings/soc/qcom,apr.h。顺序和 MicLink.h 里的 MIC_PROBE_* 一致
const struct mic_probe mic_probes[MIC_PROBES] = {
  {"core versions", CORE, CORE_GET_VERSIONS}, {"core state", CORE, CORE_GET_STATE},
  {"AFE", AFE, CORE_GET_VERSIONS}, {"AFE stop", AFE, AFE_STOP},             // 停止一个没有启动的端口
  {"ASM", ASM, CORE_GET_VERSIONS}, {"ADM", ADM, CORE_GET_VERSIONS},
  {"VPM", 6, CORE_GET_VERSIONS}, {"VSM", 5, CORE_GET_VERSIONS}, {"LSM", 13, CORE_GET_VERSIONS}, {"USM", 12, CORE_GET_VERSIONS},
};

uint32_t mic_ask(struct mic_link *link, unsigned probe, uint8_t *out, uint32_t capacity)
{
  uint8_t body[4];
  struct writer w = {body, body + sizeof(body), false};
  if (probe >= MIC_PROBES) return 0;
  const struct mic_probe *p = &mic_probes[probe];
  if (p->opcode == AFE_STOP) { put16(&w, PORT); put16(&w, 0); }
  struct apr_message m = {.kind = KIND_COMMAND, .service = p->service, .token = next_token(link, 0x100 + probe), .opcode = p->opcode,
                          .payload = body, .size = (uint32_t)(w.at - body)};
  uint32_t length = apr_encode(out, capacity, &m);
  link->service = m.service;
  link->token = m.token;
  link->status = link->answer = link->word = 0;
  link->probing = link->waiting = length != 0;
  return length;
}

uint32_t mic_read(struct mic_link *link, uint32_t index, uint8_t *out, uint32_t capacity)
{
  uint8_t body[20];
  struct writer w = {body, body + sizeof(body), false};
  uint64_t address = link->buffer + (uint64_t)index * link->period_bytes;
  if (index >= link->periods) return 0;
  put32(&w, (uint32_t)address); put32(&w, (uint32_t)(address >> 32));
  put32(&w, link->map_handle); put32(&w, link->period_bytes); put32(&w, index);
  link->lends++;
  struct apr_message m = {.kind = KIND_COMMAND, .service = ASM, .source_port = SESSION_PORT, .target_port = SESSION_PORT,
                          .token = read_token(link, index), .opcode = ASM_READ, .payload = body, .size = sizeof(body)};
  uint32_t length = apr_encode(out, capacity, &m);
  if (length) { link->lent |= 1u << index; link->issued[index] = m.token; }
  return length;
}

void mic_abandon(struct mic_link *link) { link->generation++; }

void mic_read_failed(struct mic_link *link, uint32_t generation, uint32_t index)
{
  if (generation == link->generation && index < link->periods) link->lent &= ~(1u << index);
}

enum mic_event mic_receive(struct mic_link *link, const void *data, uint32_t size, uint32_t *index, uint32_t *bytes)
{
  struct apr_message m;
  if (!apr_decode(data, size, &m) || m.kind > KIND_REPLY) { link->strange++; return MIC_NOTHING; }
  uint32_t first = m.size >= 4 ? get32(m.payload) : 0, second = m.size >= 8 ? get32(m.payload + 4) : 0;

  if (m.service == ASM && m.opcode == ASM_READ_DONE) {
    // 状态、地址（两个字）、映射编号、数据长度、偏移、时间（两个字）、标志、帧数、序号
    if (m.size < 24) { link->strange++; return MIC_NOTHING; }
    uint64_t address = second | (uint64_t)get32(m.payload + 8) << 32;
    uint32_t length = get32(m.payload + 16), offset = get32(m.payload + 20), n = m.token & 0xF;
    if (n >= link->periods) { link->strange++; return MIC_NOTHING; }
    if (!current(link, m.token, n)) { link->stale++; return MIC_NOTHING; }
    // 从这里起这一段回到我们手里，内容不对也一样
    link->lent &= ~(1u << n);
    if (address != link->buffer + (uint64_t)n * link->period_bytes ||
        first != 0 || offset > link->period_bytes || length > link->period_bytes - offset) { link->strange++; return MIC_NOTHING; }
    *index = n;
    *bytes = offset ? 0 : length;     // 数据总是从头开始；不是时按没有数据处理
    return MIC_FILLED;
  }

  if (m.service == ASM && m.opcode == ASM_READ_ENDED) return MIC_NOTHING;

  // 只接受正在等的那一个回答，迟到的不算
  bool basic = m.opcode == BASIC_RESULT;
  if (!link->waiting || m.service != link->service || m.token != link->token || (basic ? m.size < 8 : !link->probing && m.opcode != link->expected)) {
    link->strange++;
    return MIC_NOTHING;
  }
  if (link->probing) {
    link->answer = m.opcode;
    link->word = first;
    link->status = basic ? second : 0;
    link->waiting = false;
    return MIC_ANSWER;
  }
  if (basic) {
    // 有专门回答的命令出错时，也用这种通用回答
    link->status = second;
    bool named = first == link->expected;
    if (!named && second == 0) return MIC_NOTHING;      // 只是“已收到”，真正的回答在后面
    link->waiting = false;
    return MIC_ANSWER;
  }
  if (m.size < 4) { link->strange++; return MIC_NOTHING; }
  switch (m.opcode) {
  case CORE_STATE: link->adsp_state = first; link->status = first ? 0 : 0xFFFFFFFF; break;
  case AFE_VOTED: link->vote[(link->token & 0xFFFF) - 1 - MIC_VOTE_MACRO] = first; break;
  case ASM_MAPPED: link->map_handle = first; link->status = first ? 0 : 0xFFFFFFFF; break;
  case ADM_OPENED:
    if (m.size < 8) { link->strange++; return MIC_NOTHING; }
    link->copp = (uint16_t)second;
    link->status = first ? first : link->copp == 0xFFFF ? 0xFFFFFFFF : 0;
    break;
  }
  link->waiting = false;
  return MIC_ANSWER;
}
