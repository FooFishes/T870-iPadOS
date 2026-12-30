// 传感器处理器上的程序：给它提供配置文件，再向它要各个传感器的数据
#pragma once
#include "DspLink.h"

namespace dsp {
bool startFileServer(Link *link);        // 连接传感器进程，之后它可以读配置、写登记表
bool startSensors(Link *link, bool verbose);   // 查找传感器并请求数据，verbose 时每秒写一次日志
}
