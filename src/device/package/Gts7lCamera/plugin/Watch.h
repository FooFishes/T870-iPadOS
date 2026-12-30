// 把相机需要的几处改动装进 mediaserverd；调试时另外查看 CMCapture 内部：它自己的报错、抛出的异常、相机节点的各路输出接到了哪里
#pragma once

void watch_start(void);                    // 只做一次
