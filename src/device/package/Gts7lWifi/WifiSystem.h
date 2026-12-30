// iPadOS 的 Wi-Fi 请求和网卡之间的转换。系统用两个 ioctl 读写编号的项目，用内核事件得知结果；
// 各项的格式来自对 17.7.11 的 IO80211 动态库的分析，见 WifiSystem.c。
// 这里不涉及内核的接口，可以在电脑上测试
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "nw_abi.h"
#ifdef __cplusplus
extern "C" {
#endif

// 事件编号，内核事件的类别是 KEV_IEEE80211_CLASS
enum { WIFI_EVENT_POWER = 1, WIFI_EVENT_SSID = 2, WIFI_EVENT_BSSID = 3, WIFI_EVENT_LINK = 4, WIFI_EVENT_JOINED = 9, WIFI_EVENT_SCANNED = 10 };
enum { WIFI_REQUEST_BYTES = 10240 };                                   // 缓冲区最多这么大

struct wifi_channel { uint16_t mhz; uint8_t passive, radar, wide40, wide80; };   // 只能被动扫描、要避让雷达、可用 40 和 80 MHz

struct wifi_request { uint32_t type, value, length; uint8_t *data; };  // data 有 length 字节，已经从进程复制进来

// 返回 errno。读取时把结果写回 value、data 和 length
int wifi_system_get(struct wifi_request *request);
int wifi_system_set(struct wifi_request *request);
enum { WIFI_SET_JOIN = 20 };
void wifi_system_describe_join(const struct wifi_request *request, char *text, size_t size);   // 写进日志的说明：认证方式和密钥长度，没有名称和密钥
void wifi_system_only(const char *name);                              // 测试用：只列出和加入这一个网络，空名称表示不限制
void wifi_system_scanned(void);                                        // 以下是网卡的消息，都来自网卡的工作线程
void wifi_system_began(void);                                          // 开始处理系统最近一次的加入请求，此后的两种消息都属于它
void wifi_system_timing(int on);                                       // 组件检查加入请求有没有超时，之前用 1、之后用 0 调用
void wifi_system_chosen(const struct nw_bss_info *network);          // 即将连接这个接入点
void wifi_system_joined(int result);
void wifi_system_lost(int reason);
int wifi_system_check(void);                                          // 网卡就绪以后，工作线程没有别的事情时调用。返回 1 表示刚发现无线没有打开

// 由使用者提供
void wifi_system_event(uint32_t code, const void *data, size_t length);
void wifi_system_link(int up);                                         // 网络接口应当报告的连接状态
void wifi_system_address(const uint8_t *address);                      // 下次连接使用的网卡地址，NULL 表示原来的。这时还不告诉系统
void wifi_system_address_changed(const uint8_t *address);              // 请求已被接受，让系统看到的网络接口也改用这个地址
void wifi_system_lock(void);                                           // 请求和网卡的消息来自不同的线程。持有时会调用这里的其他函数和组件的接口
void wifi_system_unlock(void);
int wifi_system_channel(int index, struct wifi_channel *channel);      // 0 表示有这一项
int wifi_system_country(uint8_t code[2]);                              // 0 表示知道所在国家
#ifdef __cplusplus
}
#endif
