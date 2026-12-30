// TxMacro.c 的测试：在模拟的寄存器上执行两张表，检查结果和先后顺序
#include "../TxMacro.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint32_t pins[0x10000 / 4], tx[0x1000 / 4], va[0x1000 / 4];

static uint32_t *cell(uint32_t address)
{
  assert(address % 4 == 0);
  if (address >= AUDIO_PINS_BASE && address < AUDIO_PINS_BASE + 0x10000) return &pins[(address - AUDIO_PINS_BASE) / 4];
  if (address >= TX_MACRO_BASE && address < TX_MACRO_BASE + 0x1000) return &tx[(address - TX_MACRO_BASE) / 4];
  assert(address >= VA_MACRO_BASE && address < VA_MACRO_BASE + 0x1000);
  return &va[(address - VA_MACRO_BASE) / 4];
}
static uint32_t at(uint32_t address) { return *cell(address); }

static void run(const struct codec_write *list, uint32_t count, int starting)
{
  for (uint32_t i = 0; i < count; i++) {
    const struct codec_write *w = &list[i];
    assert((w->value & ~w->mask) == 0 && w->wait <= 300);
    uint32_t *c = cell(w->address);
    *c = (*c & ~w->mask) | w->value;
    if (!starting) continue;
    for (int n = 0; n < 2; n++) {
      uint32_t path = at(TX_MACRO_BASE + 0x400 + 0x80 * n);
      // 解调器打开时钟之前，模块时钟和麦克风时钟都已经打开，并且是静音的
      if (w->address == TX_MACRO_BASE + 0x400 + 0x80 * n && w->mask == 0x20)
        assert(path & 0x10 && at(TX_MACRO_BASE) & 1 && at(TX_MACRO_BASE + 4) & 1 && at(VA_MACRO_BASE) & 1 && at(VA_MACRO_BASE + 0x84 + 4 * n) & 1);
    }
  }
}

int main(void)
{
  // 复位后的值，取自 Linux 的 tx_defaults
  for (int round = 0; round < 2; round++) {
    if (!round) {
      va[0x94 / 4] = 0x80;
      for (int n = 0; n < 2; n++) { tx[(0x400 + 0x80 * n) / 4] = 0x04; tx[(0x404 + 0x80 * n) / 4] = 0x10; tx[(0x418 + 0x80 * n) / 4] = 1; }
    }
    run(mic_codec_start, mic_codec_start_count, 1);
    assert(at(AUDIO_PINS_BASE + 0x6000) == 0x204 && at(AUDIO_PINS_BASE + 0x8000) == 0x204);     // 时钟：麦克风功能，输出
    assert(at(AUDIO_PINS_BASE + 0x7000) == 0x004 && at(AUDIO_PINS_BASE + 0x9000) == 0x004);     // 数据：输入
    assert(at(VA_MACRO_BASE + 0x04) == 1 && at(VA_MACRO_BASE + 0x80) == 2 && at(VA_MACRO_BASE + 0x94) == 0);
    assert(at(VA_MACRO_BASE + 0x84) == 5 && at(VA_MACRO_BASE + 0x88) == 5);
    assert(at(TX_MACRO_BASE + 0x100) == 0x20 && at(TX_MACRO_BASE + 0x108) == 0x40);            // DMIC1 和 DMIC3，0 表示不接
    for (int n = 0; n < 2; n++) {
      uint32_t base = TX_MACRO_BASE + 0x400 + 0x80 * n;
      assert(at(base) == 0x24 && at(base + 4) == 0xB0 && at(base + 0xC) == 1 && at(base + 0x18) == 1);
    }
    // 增益和测试用的停时钟都只影响自己那一只麦克风
    run(&mic_codec_test_gain[1], 1, 0);
    assert(at(TX_MACRO_BASE + 0x40C) == 1 && at(TX_MACRO_BASE + 0x48C) == 18);
    run(mic_codec_test_gain, 2, 0);
    assert(at(TX_MACRO_BASE + 0x40C) == 18 && at(TX_MACRO_BASE + 0x48C) == 18);
    run(mic_codec_gain, 2, 0);
    assert(at(TX_MACRO_BASE + 0x40C) == 1 && at(TX_MACRO_BASE + 0x48C) == 1);
    run(&mic_codec_other_edge, 1, 0);
    assert(at(TX_MACRO_BASE + 0x100) == 0x10 && at(TX_MACRO_BASE + 0x108) == 0x40);
    run(&mic_codec_main_edge, 1, 0);
    assert(at(TX_MACRO_BASE + 0x100) == 0x20 && at(TX_MACRO_BASE + 0x108) == 0x40);
    assert(cell(AUDIO_PIN_LEVEL(6)) == cell(AUDIO_PINS_BASE + 0x6004) && cell(AUDIO_PIN_LEVEL(9)));
    run(&mic_codec_silence[1], 1, 0);
    assert(at(VA_MACRO_BASE + 0x84) == 5 && at(VA_MACRO_BASE + 0x88) == 4);
    run(mic_codec_stop, mic_codec_stop_count, 0);
    assert(!(at(TX_MACRO_BASE) & 1) && !(at(VA_MACRO_BASE) & 1) && !(at(VA_MACRO_BASE + 0x84) & 1) && !(at(AUDIO_PINS_BASE + 0x6000) & 0x200));
  }
  // 时钟打开之前只读引脚和时钟开关，不读解调器
  assert(mic_codec_early_count < mic_codec_probe_count);
  for (uint32_t i = 0; i < mic_codec_probe_count; i++)
    assert((mic_codec_probes[i].address >= TX_MACRO_BASE + 0x100 && mic_codec_probes[i].address < TX_MACRO_BASE + 0x1000) == (i >= mic_codec_early_count));
  for (uint32_t i = 0; i < mic_codec_probe_count; i++) assert(cell(mic_codec_probes[i].address) && mic_codec_probes[i].name[0]);
  puts("TxMacro 通过");
}
