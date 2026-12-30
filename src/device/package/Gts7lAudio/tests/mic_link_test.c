// MicLink.c 的测试：用一个模拟的 ADSP 检查每条命令的内容，再作出回答
#include "../MicLink.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define BUFFER 0x1C1234000ull       // SMMU 编号 1 在第 32 位以上
#define PERIOD 1920u
#define PERIODS 8u

// ---- 模拟的 ADSP。只接受顺序正确、内容正确的命令 ----

struct dsp {
  bool votes[2], clocks[4], format, started, mapped, open, device, routed, encoder, running;
  uint32_t queue[16], queued, filled;
  uint32_t refuse;                  // 对这个命令回答错误
};

static uint32_t u16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t u32(const uint8_t *p) { return u16(p) | u16(p + 2) << 16; }
static void w16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *p, uint32_t v) { w16(p, v); w16(p + 2, v >> 16); }

static uint32_t reply(const uint8_t *request, uint8_t *out, uint32_t opcode, const uint32_t *words, uint32_t count)
{
  w16(out, 0x150); w16(out + 2, 20 + 4 * count);
  memcpy(out + 4, request + 8, 4); memcpy(out + 8, request + 4, 4);     // 双方对调
  memcpy(out + 12, request + 12, 4);
  w32(out + 16, opcode);
  for (uint32_t i = 0; i < count; i++) w32(out + 20 + 4 * i, words[i]);
  return 20 + 4 * count;
}

static uint32_t dsp_receive(struct dsp *d, const uint8_t *p, uint32_t size, uint8_t *out)
{
  assert(size >= 20 && size % 4 == 0 && u16(p) == 0x250 && u16(p + 2) == size);   // 命令，头部 5 个字
  assert(p[4] == p[8] && p[5] == 5 && p[9] == 4);
  uint32_t opcode = u32(p + 16), n = size - 20;
  const uint8_t *b = p + 20;
  uint32_t result[2] = {opcode, 0};
  if (opcode == d->refuse) { result[1] = 2; return reply(p, out, 0x110E8, result, 2); }
  bool power = d->votes[0] && d->votes[1], clocks = d->clocks[0] && d->clocks[1] && d->clocks[2] && d->clocks[3];

  switch (p[8] << 24 | opcode) {
  case 3 << 24 | 0x12905: assert(n == 0); return reply(p, out, 0x12906, (uint32_t[]){9, 3, 0x40002}, 3);
  case 3 << 24 | 0x1290C: assert(n == 0); return reply(p, out, 0x1290D, (uint32_t[]){1}, 1);
  case 4 << 24 | 0x100F4: {
    assert(n == 12 && b[11] == 0);
    uint32_t which = u32(b) - 3;
    assert(which < 2 && !d->votes[which]);
    d->votes[which] = true;
    return reply(p, out, 0x100F5, (uint32_t[]){0x500 + which}, 1);
  }
  case 4 << 24 | 0x100F6: assert(n == 8 && u32(b + 4) == 0x500 + u32(b) - 3 && !d->clocks[0]); d->votes[u32(b) - 3] = false; break;
  case 4 << 24 | 0x100F3: {
    static const uint32_t ids[] = {0x30C, 0x30D, 0x30B, 0x310};
    assert(power && n == 16 + 12 + 20 && u32(b) == 32 && !u32(b + 4) && !u32(b + 8) && !u32(b + 12));
    assert(u32(b + 16) == 0x1028F && u32(b + 20) == 0x10290 && u16(b + 24) == 20);
    bool on = u32(b + 44);
    assert(u32(b + 28) == 1 && u32(b + 36) == (on ? 19200000 : 0) && u16(b + 40) == 1 && u16(b + 42) == 0);
    for (int i = 0; i < 4; i++) if (ids[i] == u32(b + 32)) { assert(d->clocks[i] != on); d->clocks[i] = on; }
    break;
  }
  case 4 << 24 | 0x100EF:
    assert(clocks && n == 16 + 12 + 16 && u16(b) == 0xB037 && u16(b + 2) == 28);
    assert(u32(b + 16) == 0x1020C && u32(b + 20) == 0x102B8 && u16(b + 24) == 16);
    assert(u32(b + 28) == 1 && u32(b + 32) == 48000 && u16(b + 36) == 16 && u16(b + 38) == 0 && u16(b + 40) == 2 && u16(b + 42) == 3);
    d->format = true; break;
  case 4 << 24 | 0x100E5: assert(d->format && n == 4 && u16(b) == 0xB037); d->started = true; break;
  case 4 << 24 | 0x100E6: assert(d->started && !d->device && n == 4 && u16(b) == 0xB037); d->started = d->format = false; break;
  case 7 << 24 | 0x10D92:
    assert(n == 20 && u16(b) == 3 && u16(b + 2) == 1 && u32(b + 8) == (uint32_t)BUFFER && u32(b + 12) == 1 && u32(b + 16) == 16384);
    d->mapped = true;
    return reply(p, out, 0x10D93, (uint32_t[]){0x77}, 1);
  case 7 << 24 | 0x10D94: assert(d->mapped && !d->open && n == 4 && u32(b) == 0x77); d->mapped = false; break;
  case 7 << 24 | 0x10DB4:
    assert(u16(p + 6) == 0x101 && u16(p + 10) == 0x101 && n == 20 && u32(b) == 0 && u32(b + 8) == 0x10C68 && u32(b + 12) == 0x10DA5 && u16(b + 16) == 16);
    d->open = true; break;
  case 7 << 24 | 0x10BCD: assert(d->open && !d->running && !d->device && n == 0); d->open = d->encoder = false; d->queued = d->filled = 0; break;
  case 8 << 24 | 0x10326:
    assert(d->started && u16(p + 10) == 0xB037 && n == 28 && u16(b) == 0 && u16(b + 2) == 2 && u16(b + 4) == 0xB037 && u32(b + 8) == 0x10312);
    assert(u16(b + 12) == 2 && u16(b + 14) == 16 && u32(b + 16) == 48000 && b[20] == 1 && b[21] == 2 && b[22] == 0);
    d->device = true;
    return reply(p, out, 0x10329, (uint32_t[]){0, 9}, 2);
  case 8 << 24 | 0x10327: assert(d->device && !d->running && n == 0 && u16(p + 10) == 9); d->device = d->routed = false; break;
  case 8 << 24 | 0x10325:
    assert(d->device && d->open && n == 16 && u32(b) == 1 && u32(b + 4) == 1 && u16(b + 8) == 1 && u16(b + 10) == 1 && u16(b + 12) == 9);
    d->routed = true; break;
  case 7 << 24 | 0x10C10:
    assert(d->routed && n == 36 && u32(b) == 0x10DA3 && u32(b + 4) == 28 && u32(b + 12) == 20 && u16(b + 16) == 2 && u16(b + 18) == 16);
    assert(u32(b + 20) == 48000 && u16(b + 24) == 1 && b[28] == 1 && b[29] == 2);
    d->encoder = true; break;
  case 7 << 24 | 0x10DAC:
    assert(d->encoder && n == 20 && u32(b + 8) == 0x77 && u32(b + 12) == PERIOD && u32(b + 16) == u32(p + 12));
    assert((u32(b) | (uint64_t)u32(b + 4) << 32) == BUFFER + (uint64_t)PERIOD * u32(p + 12));
    d->queue[d->queued++ % 16] = u32(p + 12);
    return 0;
  case 7 << 24 | 0x10DAA: assert(d->encoder && d->queued && n == 12); d->running = true; break;
  case 7 << 24 | 0x10BD3: assert(d->running && n == 0); d->running = false; break;
  default: printf("模拟的 ADSP 不认识 %u %#x\n", p[8], opcode); assert(0);
  }
  return reply(p, out, 0x110E8, result, 2);
}

// 写满排在最前面的一段
static uint32_t dsp_fill(struct dsp *d, uint8_t *out)
{
  assert(d->running && d->filled < d->queued);
  uint32_t index = d->queue[d->filled++ % 16];
  uint64_t address = BUFFER + (uint64_t)index * PERIOD;
  uint32_t words[] = {0, (uint32_t)address, (uint32_t)(address >> 32), 0x77, PERIOD, 0, 0, 0, 0, 480, index};
  uint8_t request[20] = {[4] = 7, [5] = 5, [6] = 1, [7] = 1, [8] = 7, [9] = 4, [10] = 1, [11] = 1, [12] = (uint8_t)index};
  uint32_t size = reply(request, out, 0x10D9A, words, 11);
  w16(out, 0x050);
  return size;
}

// ---- 测试 ----

static bool perform(struct mic_link *link, struct dsp *dsp, enum mic_step step, bool undo)
{
  uint8_t request[APR_MAX_MESSAGE], answer[APR_MAX_MESSAGE];
  uint32_t index, bytes, size = mic_request(link, step, undo, request, sizeof(request));
  if (!size) { assert(undo); return true; }
  size = dsp_receive(dsp, request, size, answer);
  assert(mic_receive(link, answer, size, &index, &bytes) == MIC_ANSWER && !link->waiting);
  assert(mic_receive(link, answer, size, &index, &bytes) == MIC_NOTHING);    // 重复的回答不算
  return link->status == 0;
}

static void test_session(void)
{
  struct dsp dsp = {0};
  struct mic_link link;
  uint8_t message[APR_MAX_MESSAGE];
  mic_link_init(&link, BUFFER, PERIOD, PERIODS);
  for (int round = 0; round < 3; round++) {
    for (int step = 0; step < MIC_STEPS; step++) {
      if (step == MIC_RUN) for (uint32_t i = 0; i < PERIODS; i++) assert(!dsp_receive(&dsp, message, mic_read(&link, i, message, sizeof(message)), message));
      assert(perform(&link, &dsp, step, false));
    }
    assert(link.adsp_state == 1 && link.map_handle == 0x77 && link.copp == 9);
    for (uint32_t i = 0; i < 100; i++) {
      uint32_t index = 99, bytes = 0, size = dsp_fill(&dsp, message);
      assert(mic_receive(&link, message, size, &index, &bytes) == MIC_FILLED && index == i % PERIODS && bytes == PERIOD);
      dsp_receive(&dsp, message, mic_read(&link, index, message, sizeof(message)), message);
    }
    for (int step = MIC_STEPS - 1; step >= 0; step--) assert(perform(&link, &dsp, step, true));
    struct dsp clean = {.format = dsp.format};
    memset(dsp.queue, 0, sizeof(dsp.queue));
    assert(memcmp(&dsp, &clean, sizeof(dsp)) == 0);        // 全部撤销干净
  }
  assert(mic_read(&link, PERIODS, message, sizeof(message)) == 0);
}

// 试探：在运行的服务都有回答，不认识的命令回答“不支持”；上一次的回答来晚了不算这一次的
static void test_probes(void)
{
  struct dsp dsp = {0};
  struct mic_link link;
  uint8_t request[APR_MAX_MESSAGE], answer[APR_MAX_MESSAGE], late[APR_MAX_MESSAGE];
  uint32_t index, bytes, size, before = 0;
  mic_link_init(&link, BUFFER, PERIOD, PERIODS);
  for (unsigned probe = 0; probe < MIC_PROBES; probe++) {
    size = mic_ask(&link, probe, request, sizeof(request));
    assert(size && link.waiting && request[8] == mic_probes[probe].service && u32(request + 16) == mic_probes[probe].opcode);
    if (before) assert(mic_receive(&link, late, before, &index, &bytes) == MIC_NOTHING && link.waiting);
    bool stop = mic_probes[probe].opcode == 0x100E6;
    if (stop) assert(size == 24 && u32(request + 20) == 0xB037);
    if (mic_probes[probe].service == 3) size = dsp_receive(&dsp, request, size, answer);
    else size = reply(request, answer, 0x110E8, (uint32_t[]){u32(request + 16), stop ? 9 : 3}, 2);
    if (probe & 1) answer[0] |= 1;                          // 头部的版本 1 也接受
    assert(mic_receive(&link, answer, size, &index, &bytes) == MIC_ANSWER && !link.waiting);
    if (probe == MIC_PROBE_VERSIONS) assert(link.answer == 0x12906 && link.word == 9 && link.status == 0);
    else if (probe == MIC_PROBE_STATE) assert(link.answer == 0x1290D && link.word == 1 && link.status == 0);
    else assert(link.answer == 0x110E8 && link.status == (stop ? 9 : 3));
    memcpy(late, answer, before = size);
  }
  assert(link.strange == MIC_PROBES - 1 && mic_ask(&link, MIC_PROBES, request, sizeof(request)) == 0);
  assert(mic_ask(&link, 0, request, 19) == 0 && !link.waiting);
  assert(!strcmp(mic_probes[MIC_PROBE_ADM].name, "ADM") && !strcmp(mic_probes[MIC_PROBE_ASM].name, "ASM"));
  // 试探之后，普通命令照常工作
  assert(perform(&link, &dsp, MIC_STATE, false) && perform(&link, &dsp, MIC_VOTE_MACRO, false));
}

// 平板停止录音时真的收到过的一条：版本 1 的 32 字节头部，“数据到此为止”。它不打断正在等的回答
static void test_ended(void)
{
  static const uint32_t message[8] = {0x00200081, 0x01010407, 0x01010507, 0x00000501, 0x00010bdd};
  struct mic_link link;
  uint8_t request[APR_MAX_MESSAGE];
  uint32_t index, bytes;
  mic_link_init(&link, BUFFER, PERIOD, PERIODS);
  assert(mic_request(&link, MIC_RUN, true, request, sizeof(request)));
  assert(mic_receive(&link, message, sizeof(message), &index, &bytes) == MIC_NOTHING && link.strange == 0 && link.waiting);
}

// 每一个命令被拒绝时，都能从结果看出来，并且能撤销前面的步骤
static void test_refusal(void)
{
  static const uint32_t opcodes[MIC_STEPS] = {0x1290C, 0x100F4, 0, 0x100F3, 0, 0, 0, 0x100EF, 0x100E5, 0x10D92, 0x10DB4, 0x10326, 0x10325, 0x10C10, 0x10DAA};
  for (int bad = 0; bad < MIC_STEPS; bad++) {
    if (!opcodes[bad]) continue;
    struct dsp dsp = {0};
    struct mic_link link;
    uint8_t message[APR_MAX_MESSAGE];
    mic_link_init(&link, BUFFER, PERIOD, PERIODS);
    int step = 0;
    for (; step < MIC_STEPS; step++) {
      if (step == bad) dsp.refuse = opcodes[bad];
      if (step == MIC_RUN) dsp_receive(&dsp, message, mic_read(&link, 0, message, sizeof(message)), message);
      if (!perform(&link, &dsp, step, false)) break;
    }
    assert(step == bad && link.status == 2);
    dsp.refuse = 0;
    while (step--) assert(perform(&link, &dsp, step, true));
    assert(!dsp.votes[0] && !dsp.votes[1] && !dsp.clocks[0] && !dsp.started && !dsp.mapped && !dsp.open && !dsp.device);
  }
}

// 收到的内容来自另一颗处理器，任何长度和数值都不能越界（由 AddressSanitizer 检查）
static void test_garbage(void)
{
  uint32_t seed = 1;
  struct mic_link link;
  uint8_t message[APR_MAX_MESSAGE];
  for (int round = 0; round < 300000; round++) {
    mic_link_init(&link, BUFFER, PERIOD, PERIODS);
    mic_request(&link, (enum mic_step)(round % MIC_STEPS), false, message, sizeof(message));
    static uint8_t exact[64];
    uint32_t size = (seed >> 8) % 65;
    uint8_t *data = exact + sizeof(exact) - size;       // 紧贴末尾，多读一个字节就会报错
    for (uint32_t i = 0; i < size; i++) { seed = seed * 1103515245 + 12345; data[i] = (uint8_t)(seed >> 16); }
    if (size >= 20 && round & 1) {                      // 头部合法，让后面的检查也走到
      static const uint32_t codes[] = {0x110E8, 0x1290D, 0x100F5, 0x10329, 0x10D93, 0x10D9A};
      w16(data, 0x150); w16(data + 2, size);
      data[4] = link.service; data[5] = 4;
      w32(data + 12, link.token); w32(data + 16, codes[(seed >> 4) % 6]);
    }
    uint32_t index = 0, bytes = 0;
    if (mic_receive(&link, data, size, &index, &bytes) == MIC_FILLED) assert(index < PERIODS && bytes <= PERIOD);
  }
}

static void test_capacity(void)
{
  uint8_t message[APR_MAX_MESSAGE];
  struct mic_link link;
  mic_link_init(&link, BUFFER, PERIOD, PERIODS);
  for (int step = 0; step < MIC_STEPS; step++) {
    uint32_t size = mic_request(&link, step, false, message, sizeof(message));
    assert(size >= 20 && size <= sizeof(message));
    assert(mic_request(&link, step, false, message, size) == size && mic_request(&link, step, false, message, size - 1) == 0 && !link.waiting);
    assert(strcmp(mic_step_name(step), "?") != 0);
  }
}

int main(void)
{
  test_ended();
  test_capacity();
  test_probes();
  test_session();
  test_refusal();
  test_garbage();
  puts("MicLink 通过");
}
