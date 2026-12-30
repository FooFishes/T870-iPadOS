// 模拟的 ADSP：只接受顺序正确、内容正确的命令，否则断言失败
#include "adsp.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

uint32_t dsp_reply(const uint8_t *request, uint8_t *out, uint32_t opcode, const uint32_t *words, uint32_t count)
{
  w16(out, 0x150); w16(out + 2, 20 + 4 * count);
  memcpy(out + 4, request + 8, 4); memcpy(out + 8, request + 4, 4);     // 双方对调
  memcpy(out + 12, request + 12, 4);
  w32(out + 16, opcode);
  for (uint32_t i = 0; i < count; i++) w32(out + 20 + 4 * i, words[i]);
  return 20 + 4 * count;
}

uint32_t dsp_receive(struct adsp *d, const uint8_t *p, uint32_t size, uint8_t *out)
{
  assert(size >= 20 && size % 4 == 0 && u16(p) == 0x250 && u16(p + 2) == size);   // 命令，头部 5 个字
  assert(p[4] == p[8] && p[5] == 5 && p[9] == 4);
  uint32_t opcode = u32(p + 16), n = size - 20;
  const uint8_t *b = p + 20;
  uint32_t result[2] = {opcode, 0};
  if (opcode == d->refuse) { result[1] = 2; return dsp_reply(p, out, 0x110E8, result, 2); }
  bool power = d->votes[0] && d->votes[1], clocks = d->clocks[0] && d->clocks[1] && d->clocks[2] && d->clocks[3];

  switch (p[8] << 24 | opcode) {
  case 3 << 24 | 0x12905: assert(n == 0); return dsp_reply(p, out, 0x12906, (uint32_t[]){9, 3, 0x40002}, 3);
  case 3 << 24 | 0x1290C: assert(n == 0); return dsp_reply(p, out, 0x1290D, (uint32_t[]){1}, 1);
  case 4 << 24 | 0x100F4: {
    assert(n == 12 && b[11] == 0);
    uint32_t which = u32(b) - 3;
    assert(which < 2 && !d->votes[which]);
    d->votes[which] = true;
    return dsp_reply(p, out, 0x100F5, (uint32_t[]){0x500 + which}, 1);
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
    return dsp_reply(p, out, 0x10D93, (uint32_t[]){0x77}, 1);
  case 7 << 24 | 0x10D94: assert(d->mapped && !d->open && n == 4 && u32(b) == 0x77); d->mapped = false; break;
  case 7 << 24 | 0x10DB4:
    assert(u16(p + 6) == 0x101 && u16(p + 10) == 0x101 && n == 20 && u32(b) == 0 && u32(b + 8) == 0x10C68 && u32(b + 12) == 0x10DA5 && u16(b + 16) == 16);
    d->open = true; break;
  case 7 << 24 | 0x10BCD: assert(d->open && !d->running && !d->device && n == 0); d->open = d->encoder = false; d->queued = d->filled = 0; break;
  case 8 << 24 | 0x10326:
    assert(d->started && u16(p + 10) == 0xB037 && n == 28 && u16(b) == 0 && u16(b + 2) == 2 && u16(b + 4) == 0xB037 && u32(b + 8) == 0x10312);
    assert(u16(b + 12) == 2 && u16(b + 14) == 16 && u32(b + 16) == 48000 && b[20] == 1 && b[21] == 2 && b[22] == 0);
    d->device = true;
    return dsp_reply(p, out, 0x10329, (uint32_t[]){0, 9}, 2);
  case 8 << 24 | 0x10327: assert(d->device && !d->running && n == 0 && u16(p + 10) == 9); d->device = d->routed = false; break;
  case 8 << 24 | 0x10325:
    assert(d->device && d->open && n == 16 && u32(b) == 1 && u32(b + 4) == 1 && u16(b + 8) == 1 && u16(b + 10) == 1 && u16(b + 12) == 9);
    d->routed = true; break;
  case 7 << 24 | 0x10C10:
    assert(d->routed && n == 36 && u32(b) == 0x10DA3 && u32(b + 4) == 28 && u32(b + 12) == 20 && u16(b + 16) == 2 && u16(b + 18) == 16);
    assert(u32(b + 20) == 48000 && u16(b + 24) == 1 && b[28] == 1 && b[29] == 2);
    d->encoder = true; break;
  case 7 << 24 | 0x10DAC:
    assert(d->encoder && n == 20 && u32(b + 8) == 0x77 && u32(b + 12) == PERIOD && u32(b + 16) == (u32(p + 12) & 0xFF));
    assert((u32(b) | (uint64_t)u32(b + 4) << 32) == BUFFER + (uint64_t)PERIOD * u32(b + 16) && d->queued - d->filled < 16);
    d->queue[d->queued++ % 16] = u32(p + 12);
    return 0;
  case 7 << 24 | 0x10DAA: assert(d->encoder && n == 12); d->running = true; break;
  case 7 << 24 | 0x10BD3: assert(d->running && n == 0); d->running = false; break;
  default: printf("模拟的 ADSP 不认识 %u %#x\n", p[8], opcode); assert(0);
  }
  return dsp_reply(p, out, 0x110E8, result, 2);
}

// 写满排在最前面的一段
uint32_t dsp_fill(struct adsp *d, uint8_t *out)
{
  assert(d->running && d->filled < d->queued);
  uint32_t token = d->queue[d->filled++ % 16], index = token & 0xFF;
  uint64_t address = BUFFER + (uint64_t)index * PERIOD;
  uint32_t words[] = {0, (uint32_t)address, (uint32_t)(address >> 32), 0x77, PERIOD, 0, 0, 0, 0, 480, index};
  uint8_t request[20] = {[4] = 7, [5] = 5, [6] = 1, [7] = 1, [8] = 7, [9] = 4, [10] = 1, [11] = 1};
  w32(request + 12, token);
  uint32_t size = dsp_reply(request, out, 0x10D9A, words, 11);
  w16(out, 0x050);
  return size;
}
