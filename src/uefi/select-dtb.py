#!/usr/bin/env python3
"""从本机的 boot 镜像里选出一份设备树，供 ABL 识别机型。

用法：select-dtb.py <boot.img> <输出.dtb> [--soc-id 356] [--soc-rev 0x20001]

三星 ABL 用 qcom,msm-id 匹配芯片版本，再叠加 dtbo 分区里的板级设备树。
输入通常是平板唯一的 boot 备份：输出不能是同一个文件，而且先写临时文件，成功才换掉原来的输出。
"""
import argparse
import os
import struct
from pathlib import Path


def root_property(tree, name):
    """读取根节点的属性。"""
    struct_offset, strings = struct.unpack_from(">II", tree, 8)
    o, depth = struct_offset, 0
    while True:
        token = struct.unpack_from(">I", tree, o)[0]
        o += 4
        if token == 1:
            depth += 1
            if depth > 1:
                return None
            o = (tree.index(b"\0", o) + 4) & ~3
        elif token == 3:
            size, label = struct.unpack_from(">II", tree, o)
            o += 8
            end = tree.index(b"\0", strings + label)
            if tree[strings + label : end].decode() == name:
                return tree[o : o + size]
            o = (o + size + 3) & ~3
        elif token in (2, 9):
            return None
        elif token != 4:
            raise ValueError(token)


def section(b):
    """设备树段在 boot 镜像里的起止位置。整个段都要在文件里。"""
    if len(b) < 1652 or b[:8] != b"ANDROID!":
        raise SystemExit("不是 boot 镜像")
    kernel, _, ramdisk, _, second, _, _, page, version = struct.unpack_from("<9I", b, 8)
    if version != 2 or page not in (2048, 4096, 8192, 16384):
        raise SystemExit("需要 header v2 的 boot 镜像")
    recovery_dtbo, dtb = struct.unpack_from("<I", b, 1632)[0], struct.unpack_from("<I", b, 1648)[0]
    pages = lambda n: -(-n // page) * page
    o = page + pages(kernel) + pages(ramdisk) + pages(second) + pages(recovery_dtbo)
    if not dtb or o + dtb > len(b):
        raise SystemExit(f"boot 镜像不完整：设备树应当在 {o} 到 {o + dtb} 字节，文件只有 {len(b)} 字节")
    return o, o + dtb


def select(b, soc_id=356, soc_rev=0x20001):
    """从 boot 镜像的内容 b 里取出对应芯片版本的设备树。每一份都要完整，而且首尾相接，正好用完这一段。"""
    o, end = section(b)
    matches = []
    while o < end:
        magic, size, structure, strings = struct.unpack(">4I", b[o : o + 16].ljust(16, b"\0"))
        if magic != 0xD00DFEED:
            raise SystemExit(f"{o:#x} 处不是设备树")
        if not (40 <= structure < size and 40 <= strings < size and o + size <= end):
            raise SystemExit(f"{o:#x} 处的设备树不完整：它有 {size} 字节，这一段只剩 {end - o} 字节")
        tree = b[o : o + size]
        try:
            ids = root_property(tree, "qcom,msm-id") or b""
        except (struct.error, ValueError):
            raise SystemExit(f"{o:#x} 处的设备树内容不对")
        if len(ids) % 8:
            raise SystemExit(f"{o:#x} 处的 qcom,msm-id 长度不对")
        pairs = list(struct.iter_unpack(">II", ids))
        print(f"{size} 字节，msm-id {[(i, hex(r)) for i, r in pairs]}")
        if (soc_id, soc_rev) in pairs:
            matches.append(tree)
        o += size
    if len(matches) != 1:
        raise SystemExit(f"匹配到 {len(matches)} 份设备树，应当正好一份")
    return matches[0]


def main():
    p = argparse.ArgumentParser()
    p.add_argument("boot", type=Path)
    p.add_argument("output", type=Path)
    p.add_argument("--soc-id", type=lambda v: int(v, 0), default=356)
    p.add_argument("--soc-rev", type=lambda v: int(v, 0), default=0x20001)
    a = p.parse_args()

    # 换个写法、符号链接、硬链接也算同一个文件
    if a.output.resolve() == a.boot.resolve() or a.output.exists() and a.output.samefile(a.boot):
        raise SystemExit("输出和输入是同一个文件")
    tree = select(a.boot.read_bytes(), a.soc_id, a.soc_rev)
    a.output.parent.mkdir(parents=True, exist_ok=True)
    target = a.output.resolve()
    part = target.with_name(f"{target.name}.part{os.getpid()}")
    try:
        f = open(part, "xb")
    except FileExistsError:
        raise SystemExit(f"{part} 已经存在，不覆盖")
    try:
        with f:
            f.write(tree)
        if part.read_bytes() != tree:
            raise SystemExit("写入后读回不一致")
        os.replace(part, target)
    finally:
        part.unlink(missing_ok=True)     # 只有自己建的才会走到这里
    print(f"已写入 {a.output}")


if __name__ == "__main__":
    main()
