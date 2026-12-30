// MicLink.c 的测试：用一个模拟的 ADSP 检查每条命令的内容，再作出回答
#include "../MicLink.h"
#include "adsp.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

// ---- 测试 ----

static bool perform(struct mic_link *link, struct adsp *dsp, enum mic_step step, bool undo)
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
  struct adsp dsp = {0};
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
    struct adsp clean = {.format = dsp.format};
    memset(dsp.queue, 0, sizeof(dsp.queue));
    assert(memcmp(&dsp, &clean, sizeof(dsp)) == 0);        // 全部撤销干净
  }
  assert(mic_read(&link, PERIODS, message, sizeof(message)) == 0);
}

static void start(struct mic_link *link, struct adsp *dsp)
{
  uint8_t message[APR_MAX_MESSAGE];
  for (int step = 0; step < MIC_STEPS; step++) {
    if (step == MIC_RUN) for (uint32_t i = 0; i < PERIODS; i++) dsp_receive(dsp, message, mic_read(link, i, message, sizeof(message)), message);
    assert(perform(link, dsp, step, false));
  }
}

// 停止以后才送到的旧的一段，又开始了一次录音也不会被当成新的；每一段在谁手里始终清楚
static void test_generations(void)
{
  struct adsp dsp = {0};
  struct mic_link link;
  uint8_t old[3][APR_MAX_MESSAGE], message[APR_MAX_MESSAGE];
  uint32_t index = 0, bytes = 0, size = 0;
  mic_link_init(&link, BUFFER, PERIOD, PERIODS);
  start(&link, &dsp);
  assert(link.lent == 0xFF);
  for (int i = 0; i < 3; i++) size = dsp_fill(&dsp, old[i]);
  assert(mic_receive(&link, old[0], size, &index, &bytes) == MIC_FILLED && index == 0 && link.lent == 0xFE);
  for (int step = MIC_STEPS - 1; step >= 0; step--) assert(perform(&link, &dsp, step, true));
  // 停止的那一刻起就不算数，不用等到下一次开始
  mic_abandon(&link);
  assert(mic_receive(&link, old[1], size, &index, &bytes) == MIC_NOTHING && link.stale == 1);
  start(&link, &dsp);
  const uint32_t strange = link.strange;
  assert(mic_receive(&link, old[2], size, &index, &bytes) == MIC_NOTHING && link.stale == 2 && link.lent == 0xFF && link.strange == strange);
  size = dsp_fill(&dsp, message);
  assert(mic_receive(&link, message, size, &index, &bytes) == MIC_FILLED && index == 0 && bytes == PERIOD);
  // 同一段通知两次：还没有再交出去时，和已经又交出去以后，都只算第一次
  uint8_t request[APR_MAX_MESSAGE];
  assert(mic_receive(&link, message, size, &index, &bytes) == MIC_NOTHING && link.stale == 3 && link.lent == 0xFE);
  dsp_receive(&dsp, request, mic_read(&link, 0, request, sizeof(request)), request);
  assert(mic_receive(&link, message, size, &index, &bytes) == MIC_NOTHING && link.stale == 4 && link.lent == 0xFF && link.strange == strange);
  // 没有还出去的不算在 ADSP 手里；上一次录音的失败不影响这一次
  mic_read_failed(&link, link.generation - 1, 0);
  assert(link.lent == 0xFF);
  mic_read_failed(&link, link.generation, 0);
  assert(link.lent == 0xFE);
  // ADSP 说这一段出错：没有声音，而且要还
  size = dsp_fill(&dsp, message);
  w32(message + 20, 5);
  assert(mic_receive(&link, message, size, &index, &bytes) == MIC_NOTHING && link.lent == 0xFC);
}

// 录很久以后标记里的次数会绕回来，正常的通知仍然都算数，每一段的旧通知都不算
static void test_long_recording(void)
{
  struct adsp dsp = {0};
  struct mic_link link;
  uint8_t message[APR_MAX_MESSAGE], old[PERIODS][APR_MAX_MESSAGE], request[APR_MAX_MESSAGE];
  uint32_t index = 0, bytes = 0;
  mic_link_init(&link, BUFFER, PERIOD, PERIODS);
  link.generation = 0xFFD;
  for (int round = 0; round < 5; round++) {
    start(&link, &dsp);
    for (uint32_t i = 0; i < 70000; i++) {
      const uint32_t size = dsp_fill(&dsp, message);
      if (i >= PERIODS) assert(mic_receive(&link, old[i % PERIODS], size, &index, &bytes) == MIC_NOTHING);
      assert(mic_receive(&link, message, size, &index, &bytes) == MIC_FILLED && index == i % PERIODS);
      memcpy(old[index], message, size);
      dsp_receive(&dsp, request, mic_read(&link, index, request, sizeof(request)), request);
    }
    for (int step = MIC_STEPS - 1; step >= 0; step--) assert(perform(&link, &dsp, step, true));
  }
  assert(link.stale == 5 * (70000 - PERIODS));
}

// 等不及的命令，它的回答在下一次发同样的命令以后才来：不算下一次的
static void test_late_answer(void)
{
  struct adsp dsp = {0};
  struct mic_link link;
  uint8_t request[APR_MAX_MESSAGE], late[APR_MAX_MESSAGE], answer[APR_MAX_MESSAGE];
  uint32_t index, bytes;
  mic_link_init(&link, BUFFER, PERIOD, PERIODS);
  uint32_t first = dsp_receive(&dsp, request, mic_request(&link, MIC_VOTE_MACRO, false, request, sizeof(request)), late);
  link.waiting = false;                                   // 等不及了
  dsp.votes[0] = false;
  uint32_t second = dsp_receive(&dsp, request, mic_request(&link, MIC_VOTE_MACRO, false, request, sizeof(request)), answer);
  assert(mic_receive(&link, late, first, &index, &bytes) == MIC_NOTHING && link.waiting);
  assert(mic_receive(&link, answer, second, &index, &bytes) == MIC_ANSWER && link.vote[0] == 0x500);
}

// 试探：在运行的服务都有回答，不认识的命令回答“不支持”；上一次的回答来晚了不算这一次的
static void test_probes(void)
{
  struct adsp dsp = {0};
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
    else size = dsp_reply(request, answer, 0x110E8, (uint32_t[]){u32(request + 16), stop ? 9 : 3}, 2);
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
    struct adsp dsp = {0};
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
    link.lent = 0xFF;
    link.issued[link.token & 0xF] = link.token;         // 让内容的检查也走到
    link.generation = link.token >> 20;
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
  test_generations();
  test_long_recording();
  test_late_answer();
  test_refusal();
  test_garbage();
  puts("MicLink 通过");
}
