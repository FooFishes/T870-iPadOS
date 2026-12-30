// 录像用的 H.264 软件编码器。没有能用的编码器时，录像在开始时就失败，不会录出空的文件
#pragma once

void encoder_start(void);                  // 只调用一次
