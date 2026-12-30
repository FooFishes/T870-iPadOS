#!/usr/bin/env python3
"""生成“记住上次的选择”用的 QEMU 测试盘：4 KiB 块，带 GPT，ipados-hashes 的最后一块可以放记录。

用法：make-disk.py <输出文件> [none|android|ipados]    none 不写记录（默认）
没有任何真机数据。GPT 的写法与 src/device/package/Gts7lUfs/tests/qemu/make-disk.py 相同。
"""
import importlib.util
import struct
import sys
from pathlib import Path

source = Path(__file__).resolve().parents[2] / "device/package/Gts7lUfs/tests/qemu/make-disk.py"
spec = importlib.util.spec_from_file_location("disk", source)
disk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(disk)

FIRST, LAST = 2048, 6143
disk.PARTS = [("boot", disk.LINUX, 64, 1087), ("ipados-hashes", disk.LINUX, FIRST, LAST), ("userdata", disk.LINUX, 8192, 16000)]
disk.main()
choice = {"none": 0, "android": 1, "ipados": 2}[sys.argv[2] if len(sys.argv) > 2 else "none"]
if choice:
    with open(sys.argv[1], "r+b") as f:
        f.seek(LAST * 4096)
        f.write(struct.pack("<8s4I", b"GTS7DUAL", 1, LAST, choice, choice ^ 0xFFFFFFFF).ljust(4096, b"\0"))
