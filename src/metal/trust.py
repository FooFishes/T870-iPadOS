#!/usr/bin/env python3
"""为 Metal 插件生成信任列表模块，供 src/uefi/build.sh 加进内核认可的程序清单。

  trust.py 插件目录 输出文件

插件是自己编译的，只有临时签名，内核按程序的 CDHash 认可它。这里直接从程序文件里算出 CDHash，
并逐页核对签名里的摘要，不依赖编译时的记录；旁边有 trust.json 时再与它对照。
"""
import hashlib
import json
import struct
import sys
from pathlib import Path

PROGRAMS = {'NativeAdrenoMetal': 'cdhash', 'libvulkan_freedreno.dylib': 'turnip_cdhash'}
PAGE = 16384   # 与内核的页大小一致，见 src/device/patches/xnu/pages-16k.patch


def cdhash(path):
    """返回 (CDHash, 签名的页大小)。只接受单一 arm64 架构、SHA-256 签名的程序。"""
    data = path.read_bytes()
    magic, cpu, _, _, commands = struct.unpack_from('<5I', data)
    if (magic, cpu) != (0xfeedfacf, 0x100000c):
        sys.exit(f'{path.name} 不是 arm64 程序')
    at, signature = 32, None
    for _ in range(commands):
        command, size = struct.unpack_from('<2I', data, at)
        if command == 0x1d:   # LC_CODE_SIGNATURE
            signature, = struct.unpack_from('<I', data, at + 8)
        at += size
    if signature is None:
        sys.exit(f'{path.name} 没有签名')
    magic, _, count = struct.unpack_from('>3I', data, signature)
    slots = dict(struct.unpack_from('>2I', data, signature + 12 + 8 * i) for i in range(count))
    if magic != 0xfade0cc0 or 0 not in slots:
        sys.exit(f'{path.name} 的签名格式不对')
    start = signature + slots[0]
    magic, length, _, _, hashes, _, _, pages, limit = struct.unpack_from('>9I', data, start)
    size, kind, _, page = struct.unpack_from('4B', data, start + 36)
    if (magic, size, kind) != (0xfade0c02, 32, 2):
        sys.exit(f'{path.name} 的签名不是 SHA-256')
    page = 1 << page
    for i in range(pages):
        if hashlib.sha256(data[i * page:min((i + 1) * page, limit)]).digest() != data[start + hashes + 32 * i:start + hashes + 32 * i + 32]:
            sys.exit(f'{path.name} 第 {i} 页与签名不符')
    return hashlib.sha256(data[start:start + length]).digest()[:20], page


def main(bundle, output):
    found = {}
    for name in PROGRAMS:
        found[name], page = cdhash(bundle / name)
        if page != PAGE:
            sys.exit(f'{name} 的签名按 {page} 字节分页，应为 {PAGE}')
    record = bundle.parent / 'trust.json'
    if record.is_file():
        expected = json.loads(record.read_text())
        if any(expected[key] != found[name].hex() for name, key in PROGRAMS.items()):
            sys.exit('CDHash 与 trust.json 不符')
    # 第 2 版模块：版本，UUID，条数，然后每条 CDHash、摘要类型（2 是 SHA-256）、标志、2 字节保留，按 CDHash 升序
    entries = b''.join(h + bytes([2, 0, 0, 0]) for h in sorted(set(found.values())))
    output.write_bytes(struct.pack('<I16sI', 2, hashlib.sha256(entries).digest()[:16], len(entries) // 24) + entries)
    for name, value in found.items():
        print(value.hex(), name)


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(Path(sys.argv[1]), Path(sys.argv[2]))
