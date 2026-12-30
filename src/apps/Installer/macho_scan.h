// 扫描 Mach-O，判断能否安装：必须是 arm64、有代码签名、且没有 FairPlay 加密（cryptid=1）。
// 纯 C，无依赖，设备上和主机测试共用。与 src/system/ipa.py 的判定一致。
#ifndef MACHO_SCAN_H
#define MACHO_SCAN_H
#include <stddef.h>
#include <stdint.h>

enum {
    MACHO_OK = 0,        // 未加密、arm64、有签名，可安装
    MACHO_REFUSE = 1,    // 不能安装，reason 写明原因
    MACHO_SKIP = -1,     // 不是 Mach-O，跳过（例如资源文件）
};

// 扫描内存里的一个文件（瘦或胖 Mach-O）。reason 至少 128 字节。
int macho_scan(const uint8_t *data, size_t len, char *reason, size_t reason_len);

#endif
