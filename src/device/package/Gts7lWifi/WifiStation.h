// 加入网络的一方：收到扫描和加入的请求后，指挥 cfg80211 完成认证、关联和 WPA2 握手。
// 上游组件把这个角色交给用户空间的 wpa_supplicant，这里在内核里自己实现。两边使用同一套消息，格式见组件的 nw_control.h。
// 所有函数都只在无线工作线程上调用
#pragma once
#include <stddef.h>
#include <stdint.h>

struct nw_bss_info;

struct station_port {
  int (*request)(const void *bytes, size_t length);         // 把一条请求交给 cfg80211，结果以后从 station_receive 回来
  void (*random)(void *bytes, size_t length);
  void (*log)(int level, const char *format, ...);
  void (*began)(void);                                      // 开始处理一次加入请求
  void (*chosen)(const struct nw_bss_info *network);        // 选中了这个接入点，即将连接
};
void station_start(const struct station_port *port, uint64_t session);
void station_receive(const void *bytes, size_t length);     // 收到的回答或事件
