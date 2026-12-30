// SPDX-License-Identifier: MIT
// SM-T870 的两个协处理器，正在编写。接口先定下来，供其他驱动使用
#include "RemoteProcessor.h"

bool dsp_start(Processor) { return false; }
DspChannel *dsp_open(Processor, const char *, DspReceive, void *) { return nullptr; }
bool dsp_send(DspChannel *, const void *, size_t) { return false; }

// 由 Gts7lPlatform 在 bsd_init 里调用
extern "C" void gts7l_dsp_start(void) {}
