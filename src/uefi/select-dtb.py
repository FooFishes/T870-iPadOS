#!/usr/bin/env python3
"""从本机的 boot 镜像里选出一份设备树，供 ABL 识别机型。

用法：select-dtb.py <boot.img> <输出.dtb> [--soc-id 356] [--soc-rev 0x20001]

三星 ABL 用 qcom,msm-id 匹配芯片版本，再叠加 dtbo 分区里的板级设备树。
"""
import argparse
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
        elif token != 4:
            return None


def select(b, soc_id=356, soc_rev=0x20001):
    """从 boot 镜像的内容 b 里取出对应芯片版本的设备树。"""
    kernel, _, ramdisk, _, second, _, _, page, version = struct.unpack_from("<9I", b, 8)
    if b[:8] != b"ANDROID!" or version != 2:
        raise SystemExit("需要 header v2 的 boot 镜像")
    recovery_dtbo, dtb = struct.unpack_from("<I", b, 1632)[0], struct.unpack_from("<I", b, 1648)[0]
    pages = lambda n: -(-n // page) * page
    o = page + pages(kernel) + pages(ramdisk) + pages(second) + pages(recovery_dtbo)
    end, matches = o + dtb, []
    while o < end and b[o : o + 4] == b"\xd0\x0d\xfe\xed":
        size = struct.unpack_from(">I", b, o + 4)[0]
        tree = b[o : o + size]
        ids = root_property(tree, "qcom,msm-id") or b""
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

    tree = select(a.boot.read_bytes(), a.soc_id, a.soc_rev)
    a.output.parent.mkdir(parents=True, exist_ok=True)
    a.output.write_bytes(tree)
    print(f"已写入 {a.output}")


if __name__ == "__main__":
    main()
