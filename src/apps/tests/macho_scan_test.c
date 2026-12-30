// macho_scan.c 的主机测试：用 gcc -fsanitize 运行（见本文件末尾的编译命令）。
#include "../Installer/macho_scan.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int ok, total;
static void check(const char *name, int cond) {
    total++; ok += cond ? 1 : 0;
    printf("%s - %s\n", cond ? "PASS" : "FAIL", name);
}

static size_t put32(uint8_t *p, uint32_t v) {
    p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; return 4;
}

// 造一个瘦 64 位 Mach-O：cpu、是否加密(cryptid)、是否有签名。写入 buf，返回长度。
static size_t thin(uint8_t *buf, uint32_t cpu, int cryptid, int sign) {
    uint32_t ncmds = (cryptid ? 1 : 0) + (sign ? 1 : 0);
    uint8_t cmds[64]; size_t c = 0;
    if (cryptid) {
        c += put32(cmds + c, 0x2c);  c += put32(cmds + c, 24);
        c += put32(cmds + c, 0);     c += put32(cmds + c, 0x1000);
        c += put32(cmds + c, cryptid); c += put32(cmds + c, 0);
    }
    if (sign) {
        c += put32(cmds + c, 0x1d);  c += put32(cmds + c, 16);
        c += put32(cmds + c, 0x2000); c += put32(cmds + c, 100);
    }
    size_t n = 0;
    n += put32(buf + n, 0xfeedfacf);  // magic
    n += put32(buf + n, cpu);         // cputype
    n += put32(buf + n, 0);           // cpusubtype
    n += put32(buf + n, 2);           // MH_EXECUTE
    n += put32(buf + n, ncmds);
    n += put32(buf + n, (uint32_t)c); // sizeofcmds
    n += put32(buf + n, 0);           // flags
    n += put32(buf + n, 0);           // reserved
    memcpy(buf + n, cmds, c); n += c;
    return n;
}

int main(void) {
    uint8_t buf[256]; char reason[128];

    size_t n = thin(buf, 0x0100000c, 0, 1);
    check("arm64 signed unencrypted -> OK", macho_scan(buf, n, reason, sizeof reason) == MACHO_OK);

    n = thin(buf, 0x0100000c, 1, 1);
    int r = macho_scan(buf, n, reason, sizeof reason);
    check("arm64 cryptid=1 -> REFUSE", r == MACHO_REFUSE && strstr(reason, "FairPlay"));

    n = thin(buf, 0x0100000c, 0, 0);
    r = macho_scan(buf, n, reason, sizeof reason);
    check("arm64 unsigned -> REFUSE", r == MACHO_REFUSE && strstr(reason, "signature"));

    n = thin(buf, 0x0100000d, 0, 1);   // 非 arm64 的 64 位程序
    r = macho_scan(buf, n, reason, sizeof reason);
    check("non-arm64 -> REFUSE", r == MACHO_REFUSE && strstr(reason, "arm64"));

    uint8_t junk[16] = {1, 2, 3, 4, 5, 6, 7, 8};
    check("non-macho -> SKIP", macho_scan(junk, sizeof junk, reason, sizeof reason) == MACHO_SKIP);

    // 胖文件：一个 arm64 分片且加密 -> REFUSE
    uint8_t fat[512]; size_t slice = thin(fat + 64, 0x0100000c, 1, 1);
    size_t f = 0;
    f += put32(fat + f, 0xcafebabe);   // 大端魔数（put32 写小端，故手工反序）
    fat[0] = 0xca; fat[1] = 0xfe; fat[2] = 0xba; fat[3] = 0xbe;
    // count = 1 (大端)
    fat[4] = 0; fat[5] = 0; fat[6] = 0; fat[7] = 1;
    // fat_arch: cputype(arm64) cpusubtype offset(64) size align  —— 全部大端
    uint32_t vals[5] = {0x0100000c, 0, 64, (uint32_t)slice, 14};
    for (int i = 0; i < 5; i++) {
        uint8_t *p = fat + 8 + 4 * i;
        p[0] = vals[i] >> 24; p[1] = vals[i] >> 16; p[2] = vals[i] >> 8; p[3] = vals[i];
    }
    r = macho_scan(fat, 64 + slice, reason, sizeof reason);
    check("fat arm64 cryptid=1 -> REFUSE", r == MACHO_REFUSE && strstr(reason, "FairPlay"));

    printf("%d/%d passed\n", ok, total);
    return ok == total ? 0 : 1;
}
