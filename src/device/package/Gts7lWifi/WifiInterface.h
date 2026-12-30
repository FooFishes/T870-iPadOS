#pragma once
#include <stdint.h>
struct nw_wifi_events;
namespace wifi {
void publish(const uint8_t *address);                                  // 网卡就绪后调用一次，建立 en0
bool handlers(struct nw_wifi_events *events);                         // 启动网卡之前调用。返回 false 时不能启动：没有锁，网卡的消息和系统的请求会互相打乱
}
extern "C" void wifi_card_address(const uint8_t *address);              // WifiModule.c：网卡下次打开时换成这个地址
extern "C" void gts7l_wifi_wake(void);                                 // Gts7lWifi.cpp：让工作线程马上处理新的请求
