#!/usr/bin/env python3
"""把 iPadOS 系统盘镜像里的 APFS 容器放进 4 KiB 块的 GPT 磁盘，供 QEMU 的 UFS 使用。

用法：make-disk.py <userdata-root.img> <userdata-root.json> <输出文件>

原始的 OS 镜像自带一层 512 字节扇区的 GPT，里面的 APFS 没有按 4 KiB 对齐，不能直接放在 UFS 上。
这里取出容器本身，每个容器占一个类型为 Apple_APFS 的分区，由系统自己的分区和 APFS 驱动识别。
"""
import json
import os
import struct
import sys
import uuid
import zlib

BLOCK, ALIGN = 4096, 256
APFS = uuid.UUID('7C3457EF-0000-11AA-AA11-00306543ECAC')


def container(image, offset):
    """返回容器在镜像里的字节偏移和长度。"""
    image.seek(offset)
    head = image.read(BLOCK)
    if head[512:520] == b'EFI PART':
        table, = struct.unpack_from('<Q', head, 512 + 72)
        image.seek(offset + table * 512)
        entry = image.read(128)
        if entry[:16] != APFS.bytes_le:
            sys.exit('第一个分区不是 APFS')
        offset += struct.unpack_from('<Q', entry, 32)[0] * 512
        image.seek(offset)
        head = image.read(BLOCK)
    magic, size, count = struct.unpack_from('<4sIQ', head, 32)
    if magic != b'NXSB' or size != BLOCK:
        sys.exit(f'{offset:#x} 处不是 4 KiB 块的 APFS 容器')
    return offset, count * size


def header(this, other, table, crc, blocks):
    body = struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x10000, 92, 0, 0, this, other, 6, blocks - 7,
                       uuid.UUID(int=870).bytes_le, table, 128, 128, crc)
    return (body[:16] + struct.pack('<I', zlib.crc32(body)) + body[20:]).ljust(BLOCK, b'\0')


def main():
    source, report, output = sys.argv[1:]
    windows = json.load(open(report, encoding='utf-8'))['windows']
    with open(source, 'rb') as image, open(output, 'wb') as disk:
        entries, at = b'', ALIGN
        for index, window in enumerate(windows):
            offset, size = container(image, window['offset'])
            if offset + size > window['offset'] + window['size']:
                sys.exit(f'{window["name"]} 的容器超出镜像')
            blocks, name = size // BLOCK, 'ipados-' + window['name'].lower()
            entries += (APFS.bytes_le + uuid.uuid5(uuid.NAMESPACE_DNS, name).bytes_le
                        + struct.pack('<QQQ', at, at + blocks - 1, 0) + name.encode('utf-16-le').ljust(72, b'\0'))
            image.seek(offset)
            disk.seek(at * BLOCK)
            while size:
                data = image.read(min(size, 16 << 20))
                if not data:
                    sys.exit('镜像不完整')
                disk.write(data)
                size -= len(data)
            print(f'{name}: 第 {at} 块起，{blocks} 块')
            at = (at + blocks + ALIGN - 1) // ALIGN * ALIGN
        total = at + ALIGN
        entries = entries.ljust(128 * 128, b'\0')
        crc = zlib.crc32(entries)
        mbr = bytearray(BLOCK)
        mbr[446:462] = struct.pack('<BBBBBBBBII', 0, 0, 2, 0, 0xee, 0xff, 0xff, 0xff, 1, min(total - 1, 0xffffffff))
        mbr[510:512] = b'\x55\xaa'
        disk.seek(0)
        disk.write(mbr + header(1, total - 1, 2, crc, total) + entries)
        disk.seek((total - 5) * BLOCK)
        disk.write(entries + header(total - 1, 1, total - 5, crc, total))
    print(f'{output}：{os.path.getsize(output)} 字节')


main()
