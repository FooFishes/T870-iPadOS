// WPA2 个人网络用到的几种计算。只用 C，在 tests/ 里用标准文档的例子检查
#pragma once
#include <stddef.h>
#include <stdint.h>

void keys_hmac_sha1(const uint8_t *key, size_t keyLength, const uint8_t *data, size_t length, uint8_t result[20]);
void keys_from_password(const char *password, size_t length, const uint8_t *ssid, size_t ssidLength, uint8_t result[32]);   // PBKDF2，4096 次
// 双方的主密钥、地址和随机数得出这次连接的密钥：签名用 16 字节，包装用 16 字节，数据用 16 字节
void keys_for_session(const uint8_t master[32], const uint8_t *station, const uint8_t *ap, const uint8_t *stationNonce, const uint8_t *apNonce, uint8_t result[48]);
int keys_unwrap(const uint8_t key[16], const uint8_t *wrapped, size_t length, uint8_t *plain);   // RFC 3394，length 包括开头 8 字节。成功返回 0
int keys_equal(const void *a, const void *b, size_t length);      // 用时与内容无关
void keys_wipe(void *bytes, size_t length);
