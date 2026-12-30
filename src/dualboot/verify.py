#!/usr/bin/env python3
"""刷写之前检查双系统镜像。只读文件，不接触平板。

用法：verify.py <双系统镜像> <安卓 boot 备份.img> [iPadOS 的 boot.img] [--elf 带符号的选择程序]

自己解析格式，不使用 build.py 的代码，这样两边犯同一个错误的可能性小一些。
任何一项不符都返回非 0，这时不要刷写。选择程序本身的内容靠 QEMU 测试保证，这里只检查它在镜像里的位置和设置。
第三个参数要是给真机编译的 boot.img（src/uefi/build.sh boot），不能是 QEMU 测试用的。
--elf 检查 build.py --elf 另存的文件和镜像是不是同一次构建的，用它查日志里的地址之前先核对。
"""
import argparse
import hashlib
import struct
import sys
import zlib
from pathlib import Path

PARTITION = 71303168
ANDROID_SHA256 = "567452725cd9514e610dfab85d64bd7a7f1a2d965a6f0c8dab24102975faeab4"   # 与备份目录里的清单相同
RAMDISK_ROOM = 0xB0000000 - 0xA8000000
FAILED = []


def check(what, good, detail=""):
    if not good:
        FAILED.append(what)
    print(f"{'通过' if good else '不符'}  {what}" + (f"（{detail}）" if detail else ""))


def fields(b):
    """Android boot 镜像头部，见 AOSP system/tools/mkbootimg 的 boot_img_hdr_v2。"""
    names = ("kernel_size", "kernel_addr", "ramdisk_size", "ramdisk_addr", "second_size", "second_addr", "tags_addr", "page_size", "version", "os")
    h = dict(zip(names, struct.unpack_from("<10I", b, 8)))
    h["recovery_dtbo_size"], h["header_size"] = struct.unpack_from("<I", b, 1632)[0], struct.unpack_from("<I", b, 1644)[0]
    h["dtb_size"] = struct.unpack_from("<I", b, 1648)[0] if h["version"] == 2 else 0
    return h


def section(b, h, wanted):
    at = h["page_size"]
    for name in ("kernel", "ramdisk", "second", "recovery_dtbo", "dtb"):
        size = h[name + "_size"]
        if name == wanted:
            return at, b[at:at + size]
        at += (size + h["page_size"] - 1) // h["page_size"] * h["page_size"]


def unpack(blob):
    if blob[:3] != b"\x1f\x8b\x08":
        return blob, 0
    d = zlib.decompressobj(31)
    data = d.decompress(blob)
    if not d.eof:
        sys.exit("gzip 数据不完整")      # 校验和不对时 decompress 已经报错
    return data, len(d.unused_data)


def stage_of(elf):
    """ELF 里 .stage 一段的内容，写进镜像的就是它。段表不对、有内容超出文件，或者 .stage 不是正好一段时返回空的。"""
    if len(elf) < 64 or elf[:6] != b"\x7fELF\x02\x01":
        return b""
    table, = struct.unpack_from("<Q", elf, 40)
    size, count, names = struct.unpack_from("<3H", elf, 58)
    if size != 64 or names >= count or table + size * count > len(elf):
        return b""
    headers = [struct.unpack_from("<2I4Q", elf, table + i * size) for i in range(count)]   # 名称、类型、标志、地址、偏移、长度
    if any(kind not in (0, 8) and at + length > len(elf) for _, kind, _, _, at, length in headers):   # 这两种在文件里没有内容
        return b""
    text = elf[headers[names][4]:][:headers[names][5]]
    found = [elf[at:at + length] for name, kind, _, _, at, length in headers if kind == 1 and text[name:].startswith(b".stage\0")]
    return found[0] if len(found) == 1 else b""


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("dual", type=Path)
    p.add_argument("android", type=Path)
    p.add_argument("ipados", type=Path, nargs="?")
    p.add_argument("--elf", type=Path)
    given = p.parse_args()
    dual, android = given.dual.read_bytes(), given.android.read_bytes()
    check("安卓备份的 SHA-256 与记录相同", hashlib.sha256(android).hexdigest() == ANDROID_SHA256)
    check("长度与 boot 分区相同", len(dual) == len(android) == PARTITION, f"{len(dual)}")
    if FAILED or dual[:8] != b"ANDROID!":
        sys.exit("后面的检查没有意义")

    h, old = fields(dual), fields(android)
    changed = [i for i in range(4096) if dual[i] != android[i]]
    check("头部只有内核长度不同", all(8 <= i < 12 for i in changed), f"改动的字节 {changed}")
    check("头部是版本 2，每页 4096 字节", h["version"] == 2 and h["page_size"] == 4096 and h["header_size"] == 1660)
    for name in ("ramdisk", "dtb"):
        a, b = section(dual, h, name), section(android, old, name)
        check(f"{name} 与安卓备份逐字节相同", a[1] == b[1] and len(b[1]) == old[name + "_size"], f"{len(b[1])} 字节，在 {a[0]:#x}")
    at, blob = section(dual, h, "dtb")
    end = (at + len(blob) + 4095) // 4096 * 4096
    check("结尾有 SEANDROIDENFORCE", dual[end:end + 16] == b"SEANDROIDENFORCE")
    footer = android[-64:]
    vbmeta, size = struct.unpack_from(">QQ", footer, 20)
    check("AVB 数据留在原来的位置，没有被盖住", footer[:4] == b"AVBf" and android[vbmeta:vbmeta + 4] == b"AVB0"
          and dual[vbmeta:] == android[vbmeta:] and end + 4096 <= vbmeta, f"{vbmeta:#x} 起，{size} 字节")

    packed = section(dual, h, "kernel")[1]
    check("内核是 gzip 格式", packed[:3] == b"\x1f\x8b\x08", f"{len(packed)} 字节")
    image, rest = unpack(packed)                                  # 解压时会核对 gzip 的校验和
    kernel, _ = unpack(section(android, old, "kernel")[1])
    check("gzip 后面没有多余内容", rest == 0)
    first, code1, offset, size = struct.unpack_from("<IIQQ", image)
    was, _, offset0, size0 = struct.unpack_from("<IIQQ", kernel)
    check("安卓内核除第一条指令和大小外逐字节相同", image[4:16] == kernel[4:16] and image[24:len(kernel)] == kernel[24:], f"{len(kernel)} 字节")
    check("arm64 内核头部", image[0x38:0x3C] == b"ARMd" and offset == offset0 == 0x80000 and size >= max(size0, len(image)), f"大小 {size:#x}，原来 {size0:#x}")
    # b 指令：高 6 位 000101，低 26 位是以 4 字节为单位的距离
    stage = (first & 0x3FFFFFF) * 4
    check("第一条指令跳到选择程序", first >> 26 == 5 and stage % 4096 == 0 and len(kernel) <= stage < len(image) - 64, f"偏移 {stage:#x}")
    if FAILED:
        sys.exit("不要刷写")
    # 从这里到安卓内核声明的结尾都归内核使用，它启动时会清零，所以选择程序可以放在这里
    check("选择程序在安卓内核的 .bss 范围里", stage >= len(kernel) and stage + 0x20000 <= size0)

    magic, version, own, original, patched, length, firmware, firmware_size, payload, payload_size, choice, wait, remember = struct.unpack_from("<8s12I", image, stage + 8)
    check("选择程序的设置", (magic, version, own, original, patched, length) == (b"GTS7DUAL", 1, stage, was, first, len(kernel)),
          f"默认 {({1: '安卓', 2: 'iPadOS'}).get(choice, '无效')}，等待 {wait / 1000:g} 秒，remember {remember}")
    check("选择程序记着安卓内核头部原来的大小", struct.unpack_from("<I", image, stage + 68)[0] == size0)
    check("默认项、等待时间、remember 有效", choice in (1, 2) and 1000 <= wait <= 60000 and remember <= 2)
    check("选择程序是真机版，不是 QEMU 测试版", struct.unpack_from("<I", image, stage + 64)[0] == 0)
    check("各部分的位置", stage < firmware < firmware + firmware_size <= payload < payload + payload_size <= len(image) and not (firmware | payload) & 4095,
          f"选择程序 {stage:#x}，UEFI {firmware:#x}，payload {payload:#x}，结尾 {payload + payload_size:#x}")
    # 三星引导器把内核放在 0xa0080000 加最多 63 个 32 KiB；payload 会被复制到 0xa8000000，不能与它重叠
    top = 0xA0080000 + 63 * 0x8000 + size
    check("最高的载入位置也不会碰到 0xa8000000", top <= 0xA8000000, f"{top:#x}")
    check("payload 放得进 UEFI 的输入区", payload_size < RAMDISK_ROOM - 0x400000 - old["ramdisk_size"], f"{payload_size} 字节")
    shim, data = image[firmware:firmware + firmware_size], image[payload:payload + payload_size]
    check("UEFI 和 payload 的开头", shim[0x38:0x3C] == b"ARMd" and data[:8] == b"UNXNFAT1")
    if given.elf:
        # 选择程序在镜像里一直到 UEFI 为止，长度以镜像为准。只有第 16 到 63 和 68 到 71 字节是 build.py 填的，其余都要相同
        code, own = stage_of(given.elf.read_bytes()), image[stage:firmware]
        same = len(code) == len(own) > 72 and code[:16] + own[16:64] + code[64:68] + own[68:72] + code[72:] == own
        check("ELF 与镜像里的选择程序是同一次构建的", same, f"{len(code)} 字节，镜像里 {len(own)} 字节")
    if given.ipados:
        single = given.ipados.read_bytes()
        s = fields(single)
        check("UEFI 与单独的 iPadOS 镜像逐字节相同", unpack(section(single, s, "kernel")[1])[0] == shim, f"{len(shim)} 字节")
        check("payload 与单独的 iPadOS 镜像逐字节相同", section(single, s, "ramdisk")[1] == data, f"{len(data)} 字节")
    else:
        print("提示：没有给出 iPadOS 的 boot.img，没有核对 UEFI 和 payload")
    print(f"SHA-256 {hashlib.sha256(dual).hexdigest()}")
    sys.exit("不要刷写" if FAILED else 0)


if __name__ == "__main__":
    main()
