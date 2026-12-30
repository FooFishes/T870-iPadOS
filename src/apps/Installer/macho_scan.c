// 见 macho_scan.h。只读内存，不写，越界一律当作“不是 Mach-O”或拒绝。
#include "macho_scan.h"
#include <string.h>
#include <stdio.h>

#define MH_MAGIC_64 0xfeedfacfu
#define FAT_MAGIC   0xcafebabeu
#define FAT_CIGAM   0xbebafecau
#define CPU_ARM64   0x0100000cu
#define LC_CODE_SIGNATURE     0x1du
#define LC_ENCRYPTION_INFO    0x21u
#define LC_ENCRYPTION_INFO_64 0x2cu

static uint32_t rd32le(const uint8_t *p) { return (uint32_t)p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t rd32be(const uint8_t *p) { return (uint32_t)p[3] | p[2] << 8 | p[1] << 16 | (uint32_t)p[0] << 24; }

// 扫描一个瘦 arm64 分片 [off,off+size)。返回 MACHO_OK / MACHO_REFUSE / MACHO_SKIP。
static int scan_slice(const uint8_t *data, size_t len, size_t off, size_t size,
                      char *reason, size_t rlen)
{
    if (off + 32 > len || size < 32 || off + size > len) {
        return MACHO_SKIP;
    }
    if (rd32le(data + off) != MH_MAGIC_64) {
        return MACHO_SKIP;                       // 只处理 64 位小端
    }
    if (rd32le(data + off + 4) != CPU_ARM64) {
        return MACHO_SKIP;                       // 非 arm64 分片，交给别的分片
    }
    uint32_t ncmds = rd32le(data + off + 16);
    size_t at = off + 32;
    int has_sig = 0;
    for (uint32_t i = 0; i < ncmds; i++) {
        if (at + 8 > off + size) {
            snprintf(reason, rlen, "load commands truncated");
            return MACHO_REFUSE;
        }
        uint32_t cmd = rd32le(data + at), cmdsize = rd32le(data + at + 4);
        if (cmdsize < 8 || at + cmdsize > off + size) {
            snprintf(reason, rlen, "bad load command size");
            return MACHO_REFUSE;
        }
        if (cmd == LC_ENCRYPTION_INFO_64 || cmd == LC_ENCRYPTION_INFO) {
            if (at + 20 <= off + size && rd32le(data + at + 16) != 0) {
                snprintf(reason, rlen, "FairPlay encrypted (cryptid=1); cannot install");
                return MACHO_REFUSE;
            }
        } else if (cmd == LC_CODE_SIGNATURE) {
            has_sig = 1;
        }
        at += cmdsize;
    }
    if (!has_sig) {
        snprintf(reason, rlen, "no code signature (ad-hoc sign it first, e.g. ldid -S)");
        return MACHO_REFUSE;
    }
    return MACHO_OK;
}

int macho_scan(const uint8_t *data, size_t len, char *reason, size_t rlen)
{
    if (reason && rlen) {
        reason[0] = 0;
    }
    if (len < 4) {
        return MACHO_SKIP;
    }
    uint32_t magic_le = rd32le(data), magic_be = rd32be(data);
    if (magic_be == FAT_MAGIC || magic_be == FAT_CIGAM) {
        uint32_t count = rd32be(data + 4);
        int saw_arm64 = 0;
        for (uint32_t i = 0; i < count; i++) {
            size_t e = 8 + 20 * (size_t)i;
            if (e + 20 > len) {
                snprintf(reason, rlen, "fat header truncated");
                return MACHO_REFUSE;
            }
            uint32_t cpu = rd32be(data + e);
            uint32_t off = rd32be(data + e + 8), size = rd32be(data + e + 12);
            if (cpu != CPU_ARM64) {
                continue;
            }
            saw_arm64 = 1;
            int r = scan_slice(data, len, off, size, reason, rlen);
            if (r != MACHO_SKIP) {
                return r;                         // arm64 分片的结论即为结论
            }
        }
        if (!saw_arm64) {
            snprintf(reason, rlen, "no arm64 slice");
            return MACHO_REFUSE;
        }
        return MACHO_SKIP;
    }
    if (magic_le == MH_MAGIC_64) {
        int r = scan_slice(data, len, 0, len, reason, rlen);
        if (r == MACHO_SKIP) {                     // 是 64 位 Mach-O 但不是 arm64
            snprintf(reason, rlen, "not an arm64 program");
            return MACHO_REFUSE;
        }
        return r;
    }
    return MACHO_SKIP;                             // 不是 Mach-O（资源文件等）
}
